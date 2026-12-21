// Zu — spike S3 (P0-3) : réception SRT -> décodage GPU -> composition -> encodage matériel, sans copie CPU.
//
// Fenêtre : MULTIVIEW (mosaïque de toutes les sources). Touches 1-9 : source envoyée à PROGRAM (coupe franche).
// PROGRAM est converti en NV12 et encodé par l'encodeur H.264 matériel du GPU, puis écrit dans un fichier .ts.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <srt.h>

#include "../common/ts.h"
#include "compositor.h"
#include "gpu.h"
#include "mf_encoder.h"
#include "sources.h"

#include <timeapi.h>   // timeBeginPeriod (après windows.h)

using namespace zu;

namespace {

struct Options {
    std::vector<int> srtPorts;
    std::vector<std::string> files;
    int clones = 1;
    int adapter = -1;
    int encoder = 0;
    int width = 1920, height = 1080, fps = 30;
    int bitrate = 8'000'000;
    int latencyMs = 120;
    int durationS = 0;
    bool headless = false;
    bool noEncode = false;
    std::string out;   // vide : zu_s3_program_AAAAMMJJ-HHMMSS.ts (aucun écrasement d'une session à l'autre)
    std::string csv;   // vide : zu_s3_stats_AAAAMMJJ-HHMMSS.csv
    bool list = false;
};

// Horodatage local AAAAMMJJ-HHMMSS pour les noms de fichiers par défaut.
std::string stamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[32];
    std::snprintf(b, sizeof b, "%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return b;
}

void usage() {
    std::printf(
        "Zu S3 — régie GPU minimale (spike P0-3)\n\n"
        "  --list                 liste les GPU et les encodeurs H.264 matériels, puis quitte\n"
        "  --srt PORT             écoute SRT (répétable : --srt 7401 --srt 7403)\n"
        "  --file F.ts            source fichier rejouée en boucle (répétable)\n"
        "  --clones N             chaque fichier est décodé N fois en parallèle (test de capacité)\n"
        "  --adapter I            GPU à utiliser (index de --list)\n"
        "  --encoder I            encodeur matériel à utiliser (index de --list)\n"
        "  --bitrate KBPS         débit PROGRAM (défaut 8000)\n"
        "  --latency MS           latence SRT de réception (défaut 120)\n"
        "  --size WxH             taille PROGRAM / MULTIVIEW (défaut 1920x1080)\n"
        "  --out F.ts             fichier de sortie PROGRAM (défaut zu_s3_program_<date-heure>.ts)\n"
        "  --no-encode            sans encodage (mesure décodage + composition seuls)\n"
        "  --duration S           arrêt automatique après S secondes + résumé\n"
        "  --headless             sans fenêtre (banc de mesure)\n"
        "  --csv F.csv            statistiques par seconde (défaut zu_s3_stats_<date-heure>.csv)\n\n"
        "L'encodage PROGRAM ne démarre qu'à la première image reçue d'une source.\n");
}

bool parse(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--list") o.list = true;
        else if (a == "--srt") o.srtPorts.push_back(std::stoi(next()));
        else if (a == "--file") o.files.push_back(next());
        else if (a == "--clones") o.clones = std::max(1, std::stoi(next()));
        else if (a == "--adapter") o.adapter = std::stoi(next());
        else if (a == "--encoder") o.encoder = std::stoi(next());
        else if (a == "--bitrate") o.bitrate = std::stoi(next()) * 1000;
        else if (a == "--latency") o.latencyMs = std::stoi(next());
        else if (a == "--out") o.out = next();
        else if (a == "--csv") o.csv = next();
        else if (a == "--no-encode") o.noEncode = true;
        else if (a == "--duration") o.durationS = std::stoi(next());
        else if (a == "--headless") o.headless = true;
        else if (a == "--size") {
            std::string s = next();
            auto x = s.find('x');
            if (x == std::string::npos) return false;
            o.width = std::stoi(s.substr(0, x));
            o.height = std::stoi(s.substr(x + 1));
        } else if (a == "-h" || a == "--help") { usage(); return false; }
        else { std::fprintf(stderr, "option inconnue : %s\n", a.c_str()); usage(); return false; }
    }
    return true;
}

// ---------------------------------------------------------------- fenêtre

std::atomic<int> gSelected{0};
std::atomic<bool> gQuit{false};

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_KEYDOWN:
            if (w >= '1' && w <= '9') gSelected = int(w - '1');
            else if (w == VK_ESCAPE) gQuit = true;
            return 0;
        case WM_CLOSE:
        case WM_DESTROY:
            gQuit = true;
            return 0;
        default:
            return DefWindowProcW(h, m, w, l);
    }
}

HWND createWindow(int w, int h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ZuS3";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    RECT r{0, 0, w, h};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowW(L"ZuS3", L"Zu S3 — MULTIVIEW", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                              r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    return hwnd;
}

// Mosaïque : grille la plus carrée possible
RECT tile(int index, int count, int W, int H) {
    const int cols = std::max(1, int(std::ceil(std::sqrt(double(count)))));
    const int rows = std::max(1, (count + cols - 1) / cols);
    const int tw = W / cols, th = H / rows;
    const int c = index % cols, r = index / cols;
    const int pad = 4;
    return RECT{c * tw + pad, r * th + pad, (c + 1) * tw - pad, (r + 1) * th - pad};
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    Options opt;
    if (!parse(argc, argv, opt)) return 1;

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION))) {
        std::fprintf(stderr, "Initialisation COM/Media Foundation impossible\n");
        return 1;
    }
    timeBeginPeriod(1);   // minuteries à 1 ms pour la cadence 30 i/s

    if (opt.list) {
        std::printf("GPU :\n");
        for (auto& a : GpuContext::listAdapters()) std::printf("  %s\n", a.c_str());
        std::printf("Encodeurs H.264 matériels (Media Foundation) :\n");
        auto encs = MfH264Encoder::list();
        if (encs.empty()) std::printf("  aucun\n");
        for (size_t i = 0; i < encs.size(); ++i) std::printf("  %zu : %s  %s\n", i, encs[i].name.c_str(), encs[i].vendor.c_str());
        return 0;
    }
    if (opt.srtPorts.empty() && opt.files.empty()) { usage(); return 1; }
    const std::string runStamp = stamp();
    if (opt.out.empty()) opt.out = "zu_s3_program_" + runStamp + ".ts";
    if (opt.csv.empty()) opt.csv = "zu_s3_stats_" + runStamp + ".csv";

    GpuContext gpu;
    if (!gpu.init(opt.adapter)) return 1;
    std::printf("GPU : %s [%s]\n", gpu.adapterName.c_str(), vendorName(gpu.vendorId));

    Compositor comp;
    if (!comp.init(gpu, opt.width, opt.height)) return 1;

    // Sources
    std::mutex srcMu;
    std::vector<std::unique_ptr<Source>> sources;
    for (auto& f : opt.files) {
        auto aus = FileSource::load(f);
        if (!aus) return 1;
        for (int c = 0; c < opt.clones; ++c) {
            std::string label = f.substr(f.find_last_of("/\\") + 1) + (opt.clones > 1 ? "#" + std::to_string(c + 1) : "");
            sources.push_back(std::make_unique<FileSource>(gpu, label, aus));
        }
    }
    srt_startup();
    std::vector<std::unique_ptr<SrtListener>> listeners;
    for (int port : opt.srtPorts) {
        auto l = std::make_unique<SrtListener>();
        if (!l->start(gpu, port, opt.latencyMs, [&](std::unique_ptr<Source> s) {
                std::lock_guard<std::mutex> lk(srcMu);
                sources.push_back(std::move(s));
            }))
            return 1;
        listeners.push_back(std::move(l));
    }

    // Encodeur PROGRAM + fichier
    std::ofstream outFile;
    std::unique_ptr<TsMuxer> mux;
    std::unique_ptr<MfH264Encoder> enc;
    std::vector<ComPtr<ID3D11Texture2D>> nv12Ring;
    if (!opt.noEncode) {
        // Le fichier n'est ouvert qu'à la première image (voir la boucle) : une régie sans source n'écrit rien.
        mux = std::make_unique<TsMuxer>([&](const uint8_t* p, size_t n) { outFile.write(reinterpret_cast<const char*>(p), std::streamsize(n)); });
        enc = std::make_unique<MfH264Encoder>();
        if (!enc->init(gpu, opt.width, opt.height, opt.fps, opt.bitrate, opt.encoder,
                       [&](const uint8_t* au, size_t n, int64_t pts, bool key) { mux->writeVideo(au, n, pts, key); })) {
            std::fprintf(stderr, "Encodeur matériel indisponible : relancez avec --no-encode pour mesurer le reste\n");
            return 1;
        }
        std::printf("Encodeur : %s, %d kb/s -> %s (dès la première image reçue)\n", enc->name().c_str(), opt.bitrate / 1000,
                    opt.out.c_str());
        // Anneau de surfaces NV12 : l'encodeur lit l'une pendant que le compositeur écrit la suivante.
        for (int i = 0; i < 8; ++i) {
            auto t = comp.createNv12();
            if (!t) { std::fprintf(stderr, "Création des surfaces NV12 impossible\n"); return 1; }
            nv12Ring.push_back(t);
        }
    }

    // Fenêtre + chaîne d'échange
    HWND hwnd = nullptr;
    ComPtr<IDXGISwapChain1> swap;
    if (!opt.headless) {
        hwnd = createWindow(opt.width / 2, opt.height / 2);
        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> ad;
        ComPtr<IDXGIFactory2> fac;
        gpu.device.As(&dxgiDev);
        dxgiDev->GetAdapter(&ad);
        ad->GetParent(IID_PPV_ARGS(&fac));
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = UINT(opt.width);
        sd.Height = UINT(opt.height);
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (!hrOk(fac->CreateSwapChainForHwnd(gpu.device.Get(), hwnd, &sd, nullptr, nullptr, &swap), "CreateSwapChainForHwnd"))
            return 1;
    }

    std::ofstream csv(opt.csv);
    csv << "t_s,source,width,height,decode_fps,input_mbps,decode_ms,cc_errors,dropped_pes,decode_errors,compose_gpu_ms,enc_fps,enc_latency_ms,enc_dropped,arrival_lag_ms,arrival_lag_max_ms\n";

    std::printf("\nEn route. Fenêtre : touches 1-9 = source vers PROGRAM, Échap = quitter.\n\n");
    std::fflush(stdout);   // console redirigée vers un fichier : journal lisible en direct
    const auto period = std::chrono::nanoseconds(1'000'000'000LL / opt.fps);
    const auto t0 = std::chrono::steady_clock::now();
    auto nextFrame = t0;
    auto nextStats = t0 + std::chrono::seconds(1);
    int64_t frameIndex = 0;
    int64_t encIndex = 0;       // images soumises à l'encodeur (PTS continus depuis la première image)
    bool encStarted = false;
    uint64_t lastEncOut = 0;
    int ringPos = 0;
    double sumCompose = 0;
    int composeSamples = 0;

    while (!gQuit) {
        if (hwnd) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        }
        std::this_thread::sleep_until(nextFrame);
        nextFrame += period;

        // Copie de la liste des dernières images (pointeurs partagés : aucune copie de pixels)
        std::vector<FramePtr> frames;
        {
            std::lock_guard<std::mutex> lk(srcMu);
            for (auto& s : sources) frames.push_back(s->latest());
        }

        comp.gpuTimerBegin();
        const int n = int(frames.size());
        const int sel = std::min(gSelected.load(), std::max(0, n - 1));
        // Toutes les opérations 3D (effacements, cadre) d'abord, puis tous les blits du processeur vidéo :
        // alterner les deux moteurs coûte une synchronisation (≈ 2 ms mesurées sur Intel UHD 620).
        comp.clear(comp.multiview(), 0.03f, 0.035f, 0.04f);
        // Repère « à l'antenne » : cadre rouge autour de la source PROGRAM dans la mosaïque. Il est tracé
        // hors du rectangle de l'image, que le blit ci-dessous est seul à toucher.
        if (n > 0 && frames[size_t(sel)]) {
            const auto& f = *frames[size_t(sel)];
            comp.outline(comp.multiview(), Compositor::fitRect(f.width, f.height, tile(sel, n, opt.width, opt.height)), 6, 0.9f,
                         0.1f, 0.1f);
        }
        comp.clear(comp.program());
        for (int i = 0; i < n; ++i)
            if (frames[size_t(i)]) comp.blit(*frames[size_t(i)], comp.multiview(), tile(i, n, opt.width, opt.height));
        if (n > 0 && frames[size_t(sel)]) comp.blit(*frames[size_t(sel)], comp.program(), RECT{0, 0, opt.width, opt.height});
        if (enc && !encStarted && std::any_of(frames.begin(), frames.end(), [](const FramePtr& f) { return bool(f); })) {
            outFile.open(opt.out, std::ios::binary);
            encStarted = true;
            std::printf("PROGRAM : première image reçue, encodage démarré -> %s\n", opt.out.c_str());
        }
        if (enc && encStarted) {
            ID3D11Texture2D* target = nv12Ring[size_t(ringPos)].Get();
            ringPos = (ringPos + 1) % int(nv12Ring.size());
            comp.toNv12(comp.program(), target);
            enc->submit(target, encIndex * 90000 / opt.fps);
            ++encIndex;
        }
        comp.gpuTimerEnd();
        sumCompose += comp.lastGpuMs();
        ++composeSamples;

        if (swap) {
            ComPtr<ID3D11Texture2D> back;
            swap->GetBuffer(0, IID_PPV_ARGS(&back));
            gpu.ctx->CopyResource(back.Get(), comp.multiview());   // copie GPU -> GPU
            swap->Present(0, 0);
        }
        ++frameIndex;

        const auto now = std::chrono::steady_clock::now();
        if (now >= nextStats) {
            nextStats += std::chrono::seconds(1);
            const double t = std::chrono::duration<double>(now - t0).count();
            const double composeMs = composeSamples ? sumCompose / composeSamples : 0;
            sumCompose = 0;
            composeSamples = 0;
            const uint64_t eo = enc ? enc->framesOut() : 0;
            const double encFps = double(eo - lastEncOut);
            lastEncOut = eo;
            std::printf("--- t=%.0f s | composition GPU %.2f ms | PROGRAM = source %d", t, composeMs, sel + 1);
            if (enc) std::printf(" | encodeur %.0f i/s, latence %.1f ms, jetées %llu", encFps, enc->avgLatencyMs(),
                                 static_cast<unsigned long long>(enc->dropped()));
            std::printf("\n");
            std::lock_guard<std::mutex> lk(srcMu);
            for (size_t i = 0; i < sources.size(); ++i) {
                SourceStats s = sources[i]->snapshot();
                std::printf("  %zu %-28s %s %4dx%-4d %5.1f i/s %6.2f Mb/s décodage %.2f ms  pertes TS %llu  retard arrivée %.0f ms (max %.0f)  %s\n",
                            i + 1, sources[i]->label().c_str(), s.connected ? "  " : "!!", s.width, s.height, s.decodeFps, s.inputMbps,
                            s.avgDecodeMs, static_cast<unsigned long long>(s.ccErrors), s.arrivalLagMs, s.arrivalLagMaxMs,
                            s.transport.c_str());
                csv << t << ',' << '"' << sources[i]->label() << '"' << ',' << s.width << ',' << s.height << ',' << s.decodeFps << ','
                    << s.inputMbps << ',' << s.avgDecodeMs << ',' << s.ccErrors << ',' << s.droppedPes << ',' << s.decodeErrors << ','
                    << composeMs << ',' << encFps << ',' << (enc ? enc->avgLatencyMs() : 0) << ',' << (enc ? enc->dropped() : 0) << ','
                    << s.arrivalLagMs << ',' << s.arrivalLagMaxMs << '\n';
            }
            csv.flush();
            std::fflush(stdout);
            if (hwnd) {
                wchar_t title[200];
                swprintf(title, 200, L"Zu S3 — MULTIVIEW — %d sources — composition %.2f ms — PROGRAM : source %d", int(sources.size()),
                         composeMs, sel + 1);
                SetWindowTextW(hwnd, title);
            }
            if (opt.durationS > 0 && t >= opt.durationS) gQuit = true;
        }
    }

    std::printf("\nArrêt...\n");
    for (auto& l : listeners) l->stop();
    {
        std::lock_guard<std::mutex> lk(srcMu);
        for (auto& s : sources) s->stop();
    }
    if (enc && !encStarted) {
        enc->stop();
        std::printf("Encodeur : aucune image reçue, aucun fichier PROGRAM écrit\n");
    } else if (enc) {
        enc->stop();
        std::printf("Encodeur : %llu images entrées, %llu sorties, %llu jetées (file pleine), %.1f Mo écrits dans %s\n",
                    static_cast<unsigned long long>(enc->framesIn()), static_cast<unsigned long long>(enc->framesOut()),
                    static_cast<unsigned long long>(enc->dropped()), double(enc->bytesOut()) / 1e6, opt.out.c_str());
    }
    std::printf("Statistiques : %s\n", opt.csv.c_str());
    srt_cleanup();
    MFShutdown();
    timeEndPeriod(1);
    return 0;
}
