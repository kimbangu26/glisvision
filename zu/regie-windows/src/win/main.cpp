// Zu Régie v0.1 — régie Simple pour Windows.
//
// Réception SRT des caméras Zu Camera -> décodage GPU -> PROGRAM (coupe ou fondu) -> enregistrement H.264 matériel.
// Interface « Régie Simple » (docs/zu/02-interfaces.md §10.5) : grand PROGRAM, vignettes des caméras, ENREGISTRER.
// Aucune image vidéo ne passe par la mémoire CPU (invariant I-7).

#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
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
#include "audio_out.h"
#include "ui.h"

#include <shlobj.h>
#include <timeapi.h>

using namespace zu;

namespace {

constexpr int W = 1920, H = 1080;   // surface d'interface et PROGRAM (la fenêtre est mise à l'échelle)
constexpr int kFps = 30;
constexpr int kFadeFrames = 15;     // fondu de 0,5 s
constexpr int kBeaconPort = 7400;   // annonce UDP de la régie sur le réseau local

struct Options {
    std::vector<int> srtPorts;
    std::vector<std::string> files;
    int adapter = -1, encoder = 0;
    int bitrate = 8'000'000;
    int latencyMs = 120;
    std::string outDir;   // vide : Vidéos\Zu
    std::string csv;      // vide : pas de statistiques détaillées
};

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string stamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[32];
    std::snprintf(b, sizeof b, "%04u-%02u-%02u_%02u-%02u-%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return b;
}

std::string knownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::string r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p))) r = narrow(p);
    CoTaskMemFree(p);
    return r;
}

// Première adresse IPv4 privée de la machine (affichée pour configurer les téléphones).
std::string localIp() {
    char host[256] = {};
    gethostname(host, sizeof host);
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    std::string best;
    if (getaddrinfo(host, nullptr, &hints, &res) == 0) {
        for (auto* a = res; a; a = a->ai_next) {
            char ip[64];
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr, ip, sizeof ip);
            const std::string s = ip;
            if (s.rfind("127.", 0) == 0 || s.rfind("169.254.", 0) == 0) continue;
            if (best.empty() || s.rfind("192.168.", 0) == 0) best = s;
        }
        freeaddrinfo(res);
    }
    return best.empty() ? "?" : best;
}

bool parse(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--srt") o.srtPorts.push_back(std::stoi(next()));
        else if (a == "--file") o.files.push_back(next());
        else if (a == "--adapter") o.adapter = std::stoi(next());
        else if (a == "--encoder") o.encoder = std::stoi(next());
        else if (a == "--bitrate") o.bitrate = std::stoi(next()) * 1000;
        else if (a == "--latency") o.latencyMs = std::stoi(next());
        else if (a == "--out-dir") o.outDir = next();
        else if (a == "--csv") o.csv = next();
        else return false;
    }
    if (o.srtPorts.empty() && o.files.empty()) o.srtPorts = {7401, 7403};
    return true;
}

// ---------------------------------------------------------------- caméras

// Une caméra = un flux principal (PROGRAM, enregistrement) et éventuellement un flux proxy (vignette).
struct Camera {
    std::string id;           // "cam1@192.168.0.190" ou nom du fichier
    std::wstring name;        // "CAM1"
    Source* main = nullptr;
    Source* proxy = nullptr;
    SourceStats stats;        // flux principal, mis à jour chaque seconde
    double rttMs = -1;
};

// "zu/cam1/main @192.168.0.190" -> id "cam1@192.168.0.190", rôle "main"
void splitLabel(const std::string& label, std::string& id, std::string& role, std::string& cam) {
    std::string path = label, ip;
    if (auto at = label.find(" @"); at != std::string::npos) { path = label.substr(0, at); ip = label.substr(at + 2); }
    role = "main";
    cam = path;
    if (path.rfind("zu/", 0) == 0) {
        const auto s = path.find('/', 3);
        cam = path.substr(3, s == std::string::npos ? std::string::npos : s - 3);
        if (s != std::string::npos) role = path.substr(s + 1);
    }
    id = cam + (ip.empty() ? "" : "@" + ip);
}

struct Registry {
    std::mutex mu;
    std::vector<std::unique_ptr<Source>> owned;   // jamais libérées avant l'arrêt : une image peut encore être affichée
    std::vector<Camera> cams;

    void add(std::unique_ptr<Source> s) {
        std::string id, role, cam;
        splitLabel(s->label(), id, role, cam);
        std::lock_guard<std::mutex> lk(mu);
        auto it = std::find_if(cams.begin(), cams.end(), [&](const Camera& c) { return c.id == id; });
        if (it == cams.end()) {
            Camera c;
            c.id = id;
            std::string up = cam;
            for (auto& ch : up) ch = char(toupper(static_cast<unsigned char>(ch)));
            c.name = widen(up);
            cams.push_back(c);
            it = cams.end() - 1;
        }
        Source*& slot = role == "proxy" ? it->proxy : it->main;
        if (slot) slot->stop();   // reconnexion du même téléphone : la nouvelle connexion remplace l'ancienne
        slot = s.get();
        owned.push_back(std::move(s));
    }
};

// ---------------------------------------------------------------- enregistrement

struct Recorder {
    std::unique_ptr<MfH264Encoder> enc;
    std::unique_ptr<TsMuxer> mux;
    std::mutex muxMu;           // vidéo écrite par le fil de l'encodeur, audio par le fil principal
    int64_t audioOffset = 0;    // PTS caméra -> PTS enregistrement, fixé au passage à l'antenne
    int audioCam = -1;
    int64_t lastAudioPts = -1;
    std::ofstream file;
    std::string path;
    int64_t frames = 0;
    std::chrono::steady_clock::time_point started;

    bool active() const { return bool(enc); }

    bool start(GpuContext& gpu, const Options& o, const std::string& dir) {
        CreateDirectoryW(widen(dir).c_str(), nullptr);
        path = dir + "\\Zu_" + stamp() + ".ts";
        file.open(widen(path), std::ios::binary);
        if (!file) { std::fprintf(stderr, "[rec] impossible de créer %s\n", path.c_str()); return false; }
        mux = std::make_unique<TsMuxer>([this](const uint8_t* p, size_t n) { file.write(reinterpret_cast<const char*>(p), std::streamsize(n)); }, true);
        enc = std::make_unique<MfH264Encoder>();
        if (!enc->init(gpu, W, H, kFps, o.bitrate, o.encoder,
                       [this](const uint8_t* au, size_t n, int64_t pts, bool key) { std::lock_guard<std::mutex> lk(muxMu); mux->writeVideo(au, n, pts, key); })) {
            enc.reset();
            mux.reset();
            file.close();
            return false;
        }
        audioCam = -1;
        lastAudioPts = -1;
        frames = 0;
        started = std::chrono::steady_clock::now();
        std::printf("[rec] début -> %s (%s)\n", path.c_str(), enc->name().c_str());
        return true;
    }

    void stop() {
        if (!enc) return;
        enc->stop();
        std::printf("[rec] fin : %llu images, %.1f Mo -> %s\n", static_cast<unsigned long long>(enc->framesOut()),
                    double(enc->bytesOut()) / 1e6, path.c_str());
        enc.reset();
        mux.reset();
        file.close();
    }
};

// ---------------------------------------------------------------- annonce réseau (découverte par les téléphones)

class Beacon {
public:
    void start(std::vector<int> ports) {
        thread_ = std::thread([this, ports] {
            SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            BOOL yes = TRUE;
            setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof yes);
            char host[128] = {};
            gethostname(host, sizeof host);
            std::string msg = "ZU-REGIE 1";
            for (int p : ports) msg += " " + std::to_string(p);
            msg += std::string(" ") + host;
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(kBeaconPort);
            to.sin_addr.s_addr = INADDR_BROADCAST;
            while (running_) {
                sendto(s, msg.data(), int(msg.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
                for (int i = 0; i < 10 && running_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            closesocket(s);
        });
    }
    void stop() {
        running_ = false;
        if (thread_.joinable()) thread_.join();
    }

private:
    std::atomic<bool> running_{true};
    std::thread thread_;
};

// ---------------------------------------------------------------- fenêtre et interaction

struct Input {
    std::atomic<int> clickX{-1}, clickY{-1};
    std::atomic<int> key{0};
    std::atomic<bool> quit{false};
} gIn;

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_LBUTTONDOWN: {
            RECT c;
            GetClientRect(h, &c);
            const int cw = std::max<LONG>(1, c.right), ch = std::max<LONG>(1, c.bottom);
            gIn.clickX = int(int64_t(short(LOWORD(l))) * W / cw);
            gIn.clickY = int(int64_t(short(HIWORD(l))) * H / ch);
            return 0;
        }
        case WM_KEYDOWN:
            gIn.key = int(w);
            return 0;
        case WM_CLOSE:
            gIn.quit = true;
            return 0;
        default:
            return DefWindowProcW(h, m, w, l);
    }
}

HWND createWindow() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ZuRegie";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(wc.hInstance, L"IDI_ZU");
    RegisterClassW(&wc);
    // 2/3 de 1920x1080 par défaut, sans dépasser l'écran
    int cw = W * 2 / 3, ch = H * 2 / 3;
    RECT r{0, 0, cw, ch};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    return CreateWindowW(L"ZuRegie", L"Zu Régie v0.1", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                         r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
}

bool inside(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
D2D1_RECT_F rf(const RECT& r) { return D2D1::RectF(float(r.left), float(r.top), float(r.right), float(r.bottom)); }
D2D1_RECT_F rf(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }

// Mise en page fixe sur 1920x1080
const RECT kPgm{320, 96, 1600, 816};
const RECT kBtnCut{40, 300, 290, 370};
const RECT kBtnFade{40, 390, 290, 460};
const RECT kBtnRec{1630, 120, 1880, 230};

std::vector<RECT> tileRects(int n) {
    std::vector<RECT> v;
    if (n <= 0) return v;
    const int gap = 16;
    const int w = std::min(256, (1840 - (n - 1) * gap) / n);
    const int h = w * 9 / 16;
    const int total = n * w + (n - 1) * gap;
    int x = (W - total) / 2;
    for (int i = 0; i < n; ++i, x += w + gap) v.push_back(RECT{x, 848, x + w, 848 + h});
    return v;
}

std::wstring fmt(const wchar_t* f, double a) {
    wchar_t b[64];
    swprintf(b, 64, f, a);
    std::wstring s = b;
    std::replace(s.begin(), s.end(), L'.', L',');
    return s;
}

std::wstring hms(int64_t s) {
    wchar_t b[32];
    swprintf(b, 32, L"%02lld:%02lld:%02lld", static_cast<long long>(s / 3600), static_cast<long long>(s / 60 % 60),
             static_cast<long long>(s % 60));
    return b;
}

double parseRtt(const std::string& t) {
    const auto p = t.find("RTT ");
    return p == std::string::npos ? -1 : std::atof(t.c_str() + p + 4);
}

}  // namespace

int main(int argc, char** argv) {
    // Journal dans %LOCALAPPDATA%\Zu (l'application n'a pas de console)
    const std::string appData = knownFolder(FOLDERID_LocalAppData) + "\\Zu";
    CreateDirectoryW(widen(appData).c_str(), nullptr);
    if (!GetConsoleWindow()) {
        _wfreopen(widen(appData + "\\zu_regie.log").c_str(), L"w", stdout);
        _wfreopen(widen(appData + "\\zu_regie.log").c_str(), L"a", stderr);
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetConsoleOutputCP(CP_UTF8);

    Options opt;
    if (!parse(argc, argv, opt)) {
        MessageBoxW(nullptr, L"Options : --srt PORT, --file F.ts, --latency MS, --bitrate KBPS, --out-dir DOSSIER", L"Zu Régie", MB_ICONINFORMATION);
        return 1;
    }
    if (opt.outDir.empty()) opt.outDir = knownFolder(FOLDERID_Videos) + "\\Zu";

    auto fatal = [](const wchar_t* what) {
        MessageBoxW(nullptr, what, L"Zu Régie — erreur", MB_ICONERROR);
        return 1;
    };
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION))) return fatal(L"Media Foundation indisponible.");
    timeBeginPeriod(1);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    GpuContext gpu;
    if (!gpu.init(opt.adapter)) return fatal(L"Aucun GPU Direct3D 11 avec décodage vidéo.");
    std::printf("Zu Régie v0.1 — GPU : %s\n", gpu.adapterName.c_str());
    Compositor comp;
    if (!comp.init(gpu, W, H)) return fatal(L"Initialisation du compositeur impossible.");
    auto uiTex = comp.createBgra(), fadeA = comp.createBgra(), fadeB = comp.createBgra();
    Ui ui;
    Quad quad;
    if (!uiTex || !fadeA || !fadeB || !ui.init(gpu, uiTex.Get()) || !quad.init(gpu)) return fatal(L"Initialisation de l'interface impossible.");
    std::vector<ComPtr<ID3D11Texture2D>> nv12Ring;
    for (int i = 0; i < 8; ++i) nv12Ring.push_back(comp.createNv12());

    Registry reg;
    for (auto& f : opt.files) {
        auto aus = FileSource::load(f);
        if (!aus) return fatal(L"Fichier vidéo illisible.");
        reg.add(std::make_unique<FileSource>(gpu, f.substr(f.find_last_of("/\\") + 1), aus));
    }
    srt_startup();
    std::vector<std::unique_ptr<SrtListener>> listeners;
    for (int port : opt.srtPorts) {
        auto l = std::make_unique<SrtListener>();
        if (!l->start(gpu, port, opt.latencyMs, [&](std::unique_ptr<Source> s) { reg.add(std::move(s)); }))
            return fatal(L"Port SRT déjà utilisé : une autre régie est peut-être ouverte.");
        listeners.push_back(std::move(l));
    }
    Beacon beacon;
    beacon.start(opt.srtPorts);
    const std::string ip = localIp();
    // Dossier d'enregistrement affiché : « Vidéos\Zu » pour le dossier par défaut, sinon le chemin (coupé si trop long)
    const std::wstring outDirShort = opt.outDir == knownFolder(FOLDERID_Videos) + "\\Zu" ? L"Vidéos\\Zu" : widen(opt.outDir);
    std::wstring portsText;
    for (size_t i = 0; i < opt.srtPorts.size(); ++i) portsText += (i ? L" / " : L"") + std::to_wstring(opt.srtPorts[i]);

    HWND hwnd = createWindow();
    ComPtr<IDXGISwapChain1> swap;
    {
        ComPtr<IDXGIDevice> dd;
        ComPtr<IDXGIAdapter> ad;
        ComPtr<IDXGIFactory2> fac;
        gpu.device.As(&dd);
        dd->GetAdapter(&ad);
        ad->GetParent(IID_PPV_ARGS(&fac));
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = W;
        sd.Height = H;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(fac->CreateSwapChainForHwnd(gpu.device.Get(), hwnd, &sd, nullptr, nullptr, &swap))) return fatal(L"Fenêtre Direct3D impossible.");
    }

    std::ofstream csv;
    if (!opt.csv.empty()) {
        csv.open(opt.csv);
        csv << "t_s,camera,decode_fps,input_mbps,cc_errors,rtt_ms,arrival_lag_ms,rec\n";
    }

    // État de production (fil principal uniquement)
    int onAir = 0;            // index de caméra à l'antenne
    int fadeFrom = -1, fadeStep = 0;
    bool useFade = false;
    Recorder rec;
    AudioMonitor monitor;
    int monitorCam = -1;
    int ringPos = 0;
    std::map<std::string, std::string> lastTally;
    std::wstring status = L"Prêt";

    const auto period = std::chrono::nanoseconds(1'000'000'000LL / kFps);
    const auto t0 = std::chrono::steady_clock::now();
    auto nextFrame = t0;
    auto nextStats = t0;

    int tallyOnAir = -1;
    // Tally : « PGM » à la caméra à l'antenne, « OFF » aux autres (sur leur connexion SRT).
    auto sendTally = [&] {
        std::lock_guard<std::mutex> lk(reg.mu);
        for (size_t i = 0; i < reg.cams.size(); ++i) {
            auto& c = reg.cams[i];
            const std::string tally = int(i) == onAir ? "ZU TALLY PGM" : "ZU TALLY OFF";
            if (c.main) c.main->sendControl(tally);
            if (c.proxy) c.proxy->sendControl(tally);
            if (lastTally[c.id] != tally) {
                lastTally[c.id] = tally;
                std::printf("[tally] %s -> %s\n", c.id.c_str(), tally.c_str() + 9);
            }
        }
    };

    auto take = [&](int idx, int camCount) {
        if (idx < 0 || idx >= camCount || idx == onAir) return;
        if (useFade && fadeFrom < 0) { fadeFrom = onAir; fadeStep = 0; }
        else fadeFrom = -1;
        onAir = idx;
    };

    while (!gIn.quit) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        std::this_thread::sleep_until(nextFrame);
        nextFrame += period;

        // --- instantané des caméras (pointeurs partagés : aucune copie de pixels)
        std::vector<FramePtr> pgmFrames, tileFrames;
        std::vector<Camera> cams;
        {
            std::lock_guard<std::mutex> lk(reg.mu);
            cams = reg.cams;
        }
        for (auto& c : cams) {
            FramePtr m = c.main ? c.main->latest() : nullptr, p = c.proxy ? c.proxy->latest() : nullptr;
            pgmFrames.push_back(m ? m : p);
            tileFrames.push_back(p ? p : m);
        }
        const int n = int(cams.size());
        const auto tiles = tileRects(n);

        // --- commandes
        if (int k = gIn.key.exchange(0)) {
            if (k >= '1' && k <= '9') take(k - '1', n);
            else if (k == 'R') { if (rec.active()) rec.stop(); else if (!rec.start(gpu, opt, opt.outDir)) status = L"Enregistrement impossible"; }
            else if (k == 'F') useFade = !useFade;
        }
        const int cx = gIn.clickX.exchange(-1), cy = gIn.clickY.exchange(-1);
        if (cx >= 0) {
            for (int i = 0; i < n; ++i) if (inside(tiles[size_t(i)], cx, cy)) take(i, n);
            if (inside(kBtnCut, cx, cy)) useFade = false;
            if (inside(kBtnFade, cx, cy)) useFade = true;
            if (inside(kBtnRec, cx, cy)) {
                if (rec.active()) rec.stop();
                else if (!rec.start(gpu, opt, opt.outDir)) status = L"Enregistrement impossible";
            }
        }
        if (onAir >= n) onAir = std::max(0, n - 1);
        if (onAir != tallyOnAir) {   // tally immédiat à chaque passage à l'antenne
            tallyOnAir = onAir;
            sendTally();
        }

        // --- PROGRAM : toutes les opérations 3D d'abord, puis le processeur vidéo (voir le rapport S3 §9)
        const FramePtr cur = n ? pgmFrames[size_t(onAir)] : nullptr;
        const FramePtr prev = (fadeFrom >= 0 && fadeFrom < n) ? pgmFrames[size_t(fadeFrom)] : nullptr;
        if (fadeFrom >= 0 && prev && cur) {
            const float t = float(fadeStep + 1) / float(kFadeFrames);
            comp.clear(fadeA.Get());
            comp.clear(fadeB.Get());
            comp.blit(*prev, fadeA.Get(), RECT{0, 0, W, H});
            comp.blit(*cur, fadeB.Get(), RECT{0, 0, W, H});
            quad.draw(fadeA.Get(), comp.program(), RECT{0, 0, W, H}, 1.f);
            quad.draw(fadeB.Get(), comp.program(), RECT{0, 0, W, H}, t);
            if (++fadeStep >= kFadeFrames) fadeFrom = -1;
        } else {
            fadeFrom = -1;
            comp.clear(comp.program());
            if (cur) comp.blit(*cur, comp.program(), RECT{0, 0, W, H});
        }
        if (rec.active()) {
            ID3D11Texture2D* target = nv12Ring[size_t(ringPos)].Get();
            ringPos = (ringPos + 1) % int(nv12Ring.size());
            comp.toNv12(comp.program(), target);
            rec.enc->submit(target, rec.frames * 90000 / kFps);
            ++rec.frames;
        }

        // --- audio de la caméra à l'antenne : écoute et enregistrement ; celui des autres caméras est jeté
        for (int i = 0; i < n; ++i) {
            if (!cams[size_t(i)].main) continue;
            auto packets = cams[size_t(i)].main->takeAudio();
            if (i != onAir) continue;
            if (monitorCam != onAir) { monitor.reset(); monitorCam = onAir; }
            for (auto& a : packets) monitor.push(a.adts.data(), a.adts.size());
            if (!rec.active() || !cur) continue;
            // L'image à l'antenne (PTS caméra) vient d'être enregistrée au PTS (frames − 1) × 3000 :
            // l'écart fixe le décalage, recalculé au changement de caméra ou si le flux saute (reconnexion).
            const int64_t off = (rec.frames - 1) * 90000 / kFps - cur->pts90k;
            if (rec.audioCam != onAir || std::llabs(off - rec.audioOffset) > 45000) { rec.audioOffset = off; rec.audioCam = onAir; }
            std::lock_guard<std::mutex> lk(rec.muxMu);
            for (auto& a : packets) {
                const int64_t pts = a.pts90k + rec.audioOffset;
                if (pts < 0 || pts <= rec.lastAudioPts) continue;
                rec.mux->writeAudio(a.adts.data(), a.adts.size(), pts);
                rec.lastAudioPts = pts;
            }
        }

        // --- interface : fond + aperçu PROGRAM (3D), habillage (Direct2D), vignettes (processeur vidéo)
        comp.clear(uiTex.Get(), colors::bg.r, colors::bg.g, colors::bg.b);
        quad.draw(comp.program(), uiTex.Get(), kPgm, 1.f);
        ui.begin();
        // barre du haut
        ui.fill(rf(0, 0, W, 72), colors::panel);
        ui.text(L"ZU", rf(32, 0, 120, 72), Font::Title, colors::text);
        ui.text(L"Régie Simple", rf(120, 0, 420, 72), Font::Normal, colors::dim);
        if (rec.active()) {
            const auto secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - rec.started).count();
            ui.dot(820, 36, 12, colors::red);
            ui.text(L"REC " + hms(secs), rf(842, 0, 1100, 72), Font::Large, colors::red);
        } else {
            ui.text(status, rf(760, 0, 1160, 72), Font::Normal, colors::dim, Align::Center);
        }
        ui.text(L"Caméras → " + widen(ip) + L"  ·  ports " + portsText, rf(1200, 0, 1888, 72), Font::Normal, colors::dim, Align::Right);
        // PROGRAM
        ui.frame(rf(kPgm.left - 3.f, kPgm.top - 3.f, kPgm.right + 3.f, kPgm.bottom + 3.f), colors::red, 4);
        ui.text(L"PROGRAM", rf(40, 96, 290, 140), Font::Large, colors::red);
        ui.text(n ? cams[size_t(onAir)].name : L"—", rf(40, 150, 300, 210), Font::Large, colors::text);
        ui.text(L"Transition", rf(40, 250, 290, 290), Font::Normal, colors::dim);
        ui.fill(rf(kBtnCut), useFade ? colors::panel : colors::panelHi, 10);
        ui.frame(rf(kBtnCut), useFade ? colors::panelHi : colors::text, 2, 10);
        ui.text(L"Coupe", rf(kBtnCut), Font::Normal, colors::text, Align::Center);
        ui.fill(rf(kBtnFade), useFade ? colors::panelHi : colors::panel, 10);
        ui.frame(rf(kBtnFade), useFade ? colors::text : colors::panelHi, 2, 10);
        ui.text(L"Fondu 0,5 s", rf(kBtnFade), Font::Normal, colors::text, Align::Center);
        ui.text(L"Clic sur une caméra", rf(40, 480, 300, 508), Font::Small, colors::dim);
        ui.text(L"ou touches 1 à 9", rf(40, 506, 300, 534), Font::Small, colors::dim);
        ui.text(L"F : coupe / fondu", rf(40, 540, 300, 568), Font::Small, colors::dim);
        ui.text(L"R : enregistrer", rf(40, 566, 300, 594), Font::Small, colors::dim);
        if (!n && cur == nullptr)
            ui.text(L"En attente d'une image…", rf(kPgm), Font::Large, colors::dim, Align::Center);
        // ENREGISTRER
        ui.fill(rf(kBtnRec), rec.active() ? colors::red : colors::panelHi, 12);
        ui.text(rec.active() ? L"■  ARRÊTER" : L"●  ENREGISTRER", rf(kBtnRec), Font::Large, colors::text, Align::Center);
        ui.text(L"Fichiers :", rf(1630, 250, 1880, 280), Font::Small, colors::dim);
        ui.text(outDirShort, rf(1630, 278, 1900, 306), Font::Small, colors::dim);
        ui.text(widen(monitor.status()), rf(1630, 330, 1900, 358), Font::Small, colors::dim);
        // vignettes
        if (!n) {
            ui.text(L"En attente des caméras. Sur le téléphone (Zu Camera) : régie " + widen(ip) + L", port " +
                        std::to_wstring(opt.srtPorts.empty() ? 0 : opt.srtPorts[0]) + L", puis DÉMARRER.",
                    rf(0, 860, W, 960), Font::Normal, colors::dim, Align::Center);
        }
        for (int i = 0; i < n; ++i) {
            const RECT& r = tiles[size_t(i)];
            const auto& c = cams[size_t(i)];
            const bool live = i == onAir;
            ui.fill(rf(r), colors::black);
            if (live) ui.frame(rf(r.left - 4.f, r.top - 4.f, r.right + 4.f, r.bottom + 4.f), colors::red, 6);
            const float y = float(r.bottom) + 6;
            ui.text(std::to_wstring(i + 1) + L"  " + c.name + (live ? L"  · ANTENNE" : L""), rf(float(r.left), y, float(r.right), y + 30),
                    Font::Normal, live ? colors::red : colors::text);
            std::wstring line;
            Color lc = colors::dim;
            const bool connected = c.main ? c.main->isConnected() : (c.proxy && c.proxy->isConnected());
            if (!connected) { line = L"déconnectée"; lc = colors::amber; }
            else {
                line = fmt(L"%.0f i/s", c.stats.decodeFps) + fmt(L" · %.1f Mb/s", c.stats.inputMbps);
                if (c.rttMs >= 0) line += fmt(L" · RTT %.0f ms", c.rttMs);
                if (c.stats.decodeFps < 25 || c.rttMs > 150) lc = colors::amber;
            }
            ui.text(line, rf(float(r.left), y + 30, float(r.right), y + 56), Font::Small, lc);
        }
        ui.end();
        for (int i = 0; i < n; ++i)
            if (tileFrames[size_t(i)]) comp.blit(*tileFrames[size_t(i)], uiTex.Get(), tiles[size_t(i)]);

        {
            ComPtr<ID3D11Texture2D> back;
            swap->GetBuffer(0, IID_PPV_ARGS(&back));
            gpu.ctx->CopyResource(back.Get(), uiTex.Get());
            swap->Present(1, 0);
        }

        // --- chaque seconde : statistiques, tally vers les téléphones
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextStats) {
            nextStats += std::chrono::seconds(1);
            const double t = std::chrono::duration<double>(now - t0).count();
            sendTally();   // répété chaque seconde : une caméra qui se reconnecte retrouve son état
            std::lock_guard<std::mutex> lk(reg.mu);
            for (size_t i = 0; i < reg.cams.size(); ++i) {
                auto& c = reg.cams[i];
                if (c.main) { c.stats = c.main->snapshot(); c.rttMs = parseRtt(c.stats.transport); }
                if (c.proxy) c.proxy->snapshot();
                if (csv.is_open())
                    csv << t << ",\"" << c.id << "\"," << c.stats.decodeFps << ',' << c.stats.inputMbps << ',' << c.stats.ccErrors << ','
                        << c.rttMs << ',' << c.stats.arrivalLagMs << ',' << (rec.active() ? 1 : 0) << '\n';
            }
            if (csv.is_open()) csv.flush();
        }
    }

    std::printf("Arrêt...\n");
    rec.stop();   // l'enregistrement en cours est finalisé avant de quitter
    beacon.stop();
    for (auto& l : listeners) l->stop();
    {
        std::lock_guard<std::mutex> lk(reg.mu);
        for (auto& s : reg.owned) s->stop();
    }
    srt_cleanup();
    WSACleanup();
    MFShutdown();
    timeEndPeriod(1);
    return 0;
}
