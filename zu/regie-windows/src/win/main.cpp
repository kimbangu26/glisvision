// Zu Régie v0.2 — régie Windows, modes Simple et Pro.
//
// Réception SRT des caméras Zu Camera + médias (vidéos, images) -> décodage GPU -> PROGRAM
// (coupe, fondu, AUTO, T-BAR) + logo et titre incrustés -> enregistrement H.264 matériel avec l'audio.
// Interfaces : docs/zu/02-interfaces.md §10.4 (Pro) et §10.5 (Simple).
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
#include "audio_out.h"
#include "compositor.h"
#include "gpu.h"
#include "media.h"
#include "mf_encoder.h"
#include "sources.h"
#include "ui.h"

#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <timeapi.h>

using namespace zu;

namespace {

constexpr int W = 1920, H = 1080;   // surface d'interface et PROGRAM (la fenêtre est mise à l'échelle)
constexpr int kFps = 30;
constexpr int kBeaconPort = 7400;   // annonce UDP de la régie sur le réseau local
constexpr Color kBlue{0.18f, 0.50f, 0.93f};   // sélection / focus de l'interface (jamais l'antenne)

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
    if (o.srtPorts.empty()) o.srtPorts = {7401, 7403};
    return true;
}

// ---------------------------------------------------------------- réglages mémorisés (%LOCALAPPDATA%\Zu\regie.txt)

struct Settings {
    bool pro = false;
    std::wstring titleName = L"Nom de l'intervenant", titleRole = L"Fonction";
    std::wstring logoPath;
    int autoMs = 1000;
    std::string path;

    void load(const std::string& p) {
        path = p;
        std::ifstream f(widen(p).c_str());
        std::string line;
        while (std::getline(f, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = line.substr(0, eq);
            const std::wstring v = widen(line.substr(eq + 1));
            if (k == "mode") pro = v == L"pro";
            else if (k == "titre_nom") titleName = v;
            else if (k == "titre_fonction") titleRole = v;
            else if (k == "logo") logoPath = v;
            else if (k == "auto_ms") autoMs = std::clamp(_wtoi(v.c_str()), 200, 5000);
        }
    }
    void save() const {
        std::ofstream f(widen(path).c_str());
        f << "mode=" << (pro ? "pro" : "simple") << "\n"
          << "titre_nom=" << narrow(titleName) << "\n"
          << "titre_fonction=" << narrow(titleRole) << "\n"
          << "logo=" << narrow(logoPath) << "\n"
          << "auto_ms=" << autoMs << "\n";
    }
};

// ---------------------------------------------------------------- sources (caméras et médias)

struct Camera {
    std::string id;           // "cam1@192.168.0.190" ou "média:<chemin>"
    std::wstring name;        // "CAM1", "INTRO.MP4"
    bool media = false;
    Source* main = nullptr;
    Source* proxy = nullptr;
    VideoFileSource* video = nullptr;   // médias vidéo : position de lecture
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

std::wstring upper(std::wstring s) {
    if (!s.empty()) CharUpperBuffW(s.data(), DWORD(s.size()));
    return s;
}

struct Registry {
    std::mutex mu;
    std::vector<std::unique_ptr<Source>> owned;   // jamais libérées avant l'arrêt : une image peut encore être affichée
    std::vector<Camera> cams;

    // Caméra Zu (fil SRT) : regroupe flux principal et proxy ; une reconnexion remplace l'ancienne connexion.
    void add(std::unique_ptr<Source> s) {
        std::string id, role, cam;
        splitLabel(s->label(), id, role, cam);
        std::lock_guard<std::mutex> lk(mu);
        auto it = std::find_if(cams.begin(), cams.end(), [&](const Camera& c) { return c.id == id; });
        if (it == cams.end()) {
            Camera c;
            c.id = id;
            c.name = upper(widen(cam));
            // les caméras passent avant les médias
            auto pos = std::find_if(cams.begin(), cams.end(), [](const Camera& x) { return x.media; });
            it = cams.insert(pos, c);
        }
        Source*& slot = role == "proxy" ? it->proxy : it->main;
        if (slot) slot->stop();
        slot = s.get();
        owned.push_back(std::move(s));
    }

    void addMedia(std::unique_ptr<Source> s, const std::wstring& path, VideoFileSource* video) {
        Camera c;
        c.id = "média:" + narrow(path) + "#" + std::to_string(owned.size());
        c.name = upper(path.substr(path.find_last_of(L"\\/") + 1));
        c.media = true;
        c.main = s.get();
        c.video = video;
        std::lock_guard<std::mutex> lk(mu);
        cams.push_back(c);
        owned.push_back(std::move(s));
    }

    void remove(size_t i) {
        std::lock_guard<std::mutex> lk(mu);
        if (i >= cams.size()) return;
        if (cams[i].main) cams[i].main->stop();
        if (cams[i].proxy) cams[i].proxy->stop();
        cams.erase(cams.begin() + std::ptrdiff_t(i));
    }
};

// Ouvre un fichier vidéo ou image et l'ajoute aux sources.
bool addMediaFile(GpuContext& gpu, Registry& reg, const std::wstring& path) {
    const std::string label = narrow(path.substr(path.find_last_of(L"\\/") + 1));
    if (isPicturePath(path)) {
        Picture pic;
        if (!loadPicture(gpu, path, pic)) { std::printf("[média] image illisible : %s\n", narrow(path).c_str()); return false; }
        reg.addMedia(std::make_unique<ImageSource>(gpu, label, pic), path, nullptr);
        std::printf("[média] image %s : %dx%d\n", label.c_str(), pic.width, pic.height);
        return true;
    }
    auto v = std::make_unique<VideoFileSource>(gpu, label, path);
    if (!v->open()) return false;
    VideoFileSource* raw = v.get();
    reg.addMedia(std::move(v), path, raw);
    return true;
}

// Boîte « Ouvrir » de Windows, dans un fil STA dédié (le fil principal reste en MTA pour Media Foundation).
std::wstring pickFile(HWND owner, const wchar_t* filter, const wchar_t* title) {
    std::wstring result;
    std::thread t([&] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t buf[MAX_PATH * 4] = {};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof ofn;
        ofn.hwndOwner = owner;
        ofn.lpstrFilter = filter;
        ofn.lpstrFile = buf;
        ofn.nMaxFile = DWORD(std::size(buf));
        ofn.lpstrTitle = title;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
        if (GetOpenFileNameW(&ofn)) result = buf;
        CoUninitialize();
    });
    t.join();
    return result;
}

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

// ---------------------------------------------------------------- fenêtre et événements (fil principal uniquement)

struct Ev {
    enum Type { Down, Move, Up, Key, Char, Drop } type;
    int x = 0, y = 0;
    bool dbl = false, ctrl = false;
    UINT code = 0;
    std::wstring file;
};
std::vector<Ev> gEvents;
bool gQuit = false;
bool gDragging = false;
// Chien de garde : étape en cours de l'image, journalisée si une image dure plus de 2 s.
std::atomic<int> gStage{0};
std::atomic<int64_t> gFrameNo{0};

POINT toUi(HWND h, LPARAM l) {
    RECT c;
    GetClientRect(h, &c);
    const int cw = std::max<LONG>(1, c.right), ch = std::max<LONG>(1, c.bottom);
    return POINT{LONG(int64_t(short(LOWORD(l))) * W / cw), LONG(int64_t(short(HIWORD(l))) * H / ch)};
}

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            const POINT p = toUi(h, l);
            SetCapture(h);
            gDragging = true;
            Ev e{Ev::Down};
            e.x = p.x; e.y = p.y; e.dbl = m == WM_LBUTTONDBLCLK;
            gEvents.push_back(e);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (gDragging) {
                const POINT p = toUi(h, l);
                Ev e{Ev::Move};
                e.x = p.x; e.y = p.y;
                gEvents.push_back(e);
            }
            return 0;
        case WM_LBUTTONUP: {
            const POINT p = toUi(h, l);
            ReleaseCapture();
            gDragging = false;
            Ev e{Ev::Up};
            e.x = p.x; e.y = p.y;
            gEvents.push_back(e);
            return 0;
        }
        case WM_KEYDOWN: {
            Ev e{Ev::Key};
            e.code = UINT(w);
            e.ctrl = GetKeyState(VK_CONTROL) < 0;
            gEvents.push_back(e);
            return 0;
        }
        case WM_CHAR: {
            Ev e{Ev::Char};
            e.code = UINT(w);
            gEvents.push_back(e);
            return 0;
        }
        case WM_DROPFILES: {
            HDROP d = reinterpret_cast<HDROP>(w);
            const UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < n; ++i) {
                wchar_t path[MAX_PATH * 2];
                if (DragQueryFileW(d, i, path, UINT(std::size(path)))) {
                    Ev e{Ev::Drop};
                    e.file = path;
                    gEvents.push_back(e);
                }
            }
            DragFinish(d);
            return 0;
        }
        case WM_CLOSE:
            gQuit = true;
            return 0;
        default:
            return DefWindowProcW(h, m, w, l);
    }
}

HWND createWindow() {
    WNDCLASSW wc{};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ZuRegie";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    RECT r{0, 0, W * 2 / 3, H * 2 / 3};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    return CreateWindowExW(WS_EX_ACCEPTFILES, L"ZuRegie", L"Zu Régie v0.2", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
}

bool inside(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
D2D1_RECT_F rf(const RECT& r) { return D2D1::RectF(float(r.left), float(r.top), float(r.right), float(r.bottom)); }
D2D1_RECT_F rf(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }
RECT grow(const RECT& r, int d) { return RECT{r.left - d, r.top - d, r.right + d, r.bottom + d}; }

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

std::wstring mmss(double s) {
    const int t = int(std::max(0.0, s));
    wchar_t b[16];
    swprintf(b, 16, L"%02d:%02d", t / 60, t % 60);
    return b;
}

double parseRtt(const std::string& t) {
    const auto p = t.find("RTT ");
    return p == std::string::npos ? -1 : std::atof(t.c_str() + p + 4);
}

// ---------------------------------------------------------------- mise en page (surface 1920x1080)

const RECT kModeSimple{300, 14, 420, 58}, kModePro{420, 14, 540, 58};
// Simple (§10.5)
const RECT kSPgm{320, 96, 1600, 816};
const RECT kSBtnCut{40, 300, 290, 370}, kSBtnFade{40, 390, 290, 460};
const RECT kSLogo{40, 560, 290, 620}, kSTitle{40, 640, 290, 700};
const RECT kSRec{1630, 120, 1880, 230};
// Pro (§10.4)
const RECT kPPvw{40, 112, 840, 562}, kPPgm{1080, 112, 1880, 562};
const RECT kPCut{870, 112, 1050, 182}, kPAuto{870, 196, 1050, 266}, kPTbar{935, 316, 985, 496}, kPDur{870, 512, 1050, 562};
const RECT kPLogo{40, 590, 220, 646}, kPLogoPick{230, 590, 400, 646};
const RECT kPTitle{430, 590, 610, 646}, kPName{620, 590, 1000, 646}, kPRole{1010, 590, 1350, 646};
const RECT kPRec{1560, 590, 1880, 646};

// Vignettes + case « ＋ Média » (la dernière).
std::vector<RECT> tileRects(int n, bool pro) {
    std::vector<RECT> v;
    const int count = n + 1, gap = 16;
    const int maxW = pro ? 240 : 256, span = 1840, top = pro ? 700 : 848;
    const int w = std::min(maxW, (span - (count - 1) * gap) / count);
    const int h = w * 9 / 16;
    const int total = count * w + (count - 1) * gap;
    int x = pro ? 40 : (W - total) / 2;
    for (int i = 0; i < count; ++i, x += w + gap) v.push_back(RECT{x, top, x + w, top + h});
    return v;
}

// ---------------------------------------------------------------- transitions

struct Transition {
    int from = -1, to = -1;   // indices de sources
    float t = 0;              // 0 = from seul, 1 = to seul
    bool autoRun = false, manual = false;
    int step = 0, frames = 15;
    bool active() const { return from >= 0 && to >= 0 && (autoRun || manual); }
};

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
        MessageBoxW(nullptr, L"Options : --srt PORT, --file MEDIA, --latency MS, --bitrate KBPS, --out-dir DOSSIER", L"Zu Régie", MB_ICONINFORMATION);
        return 1;
    }
    if (opt.outDir.empty()) opt.outDir = knownFolder(FOLDERID_Videos) + "\\Zu";
    Settings cfg;
    cfg.load(appData + "\\regie.txt");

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
    std::printf("Zu Régie v0.2 — GPU : %s\n", gpu.adapterName.c_str());
    Compositor comp;
    if (!comp.init(gpu, W, H)) return fatal(L"Initialisation du compositeur impossible.");
    auto uiTex = comp.createBgra(), mixA = comp.createBgra(), mixB = comp.createBgra(), titleTex = comp.createBgra();
    Ui ui, titleUi;
    Quad quad;
    if (!uiTex || !mixA || !mixB || !titleTex || !ui.init(gpu, uiTex.Get()) || !titleUi.init(gpu, titleTex.Get()) || !quad.init(gpu))
        return fatal(L"Initialisation de l'interface impossible.");
    std::vector<ComPtr<ID3D11Texture2D>> nv12Ring;
    for (int i = 0; i < 8; ++i) nv12Ring.push_back(comp.createNv12());

    Registry reg;
    for (auto& f : opt.files) addMediaFile(gpu, reg, widen(f));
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
    const std::wstring outDirShort = opt.outDir == knownFolder(FOLDERID_Videos) + "\\Zu" ? L"Vidéos\\Zu" : widen(opt.outDir);
    std::wstring portsText;
    for (size_t i = 0; i < opt.srtPorts.size(); ++i) portsText += (i ? L" / " : L"") + std::to_wstring(opt.srtPorts[i]);

    // Logo mémorisé
    Picture logo;
    if (!cfg.logoPath.empty() && !loadPicture(gpu, cfg.logoPath, logo)) cfg.logoPath.clear();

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

    // ------------------------------------------------ état de production (fil principal uniquement)
    int pgm = 0, pvw = 1;            // sources à l'antenne et en préparation
    bool simpleFade = true;          // Simple : coupe ou fondu 0,5 s
    Transition tr;
    bool logoOn = false, titleOn = false;
    float logoA = 0, titleA = 0;     // opacités animées (150 ms)
    bool titleDirty = true;
    int focus = 0;                   // champ de texte actif : 0 aucun, 1 nom, 2 fonction
    Recorder rec;
    AudioMonitor monitor;
    int monitorCam = -1;
    int ringPos = 0;
    std::map<std::string, std::string> lastTally;
    std::wstring status = L"Prêt";
    std::string pgmId, pvwId;        // suivi par identifiant : les indices bougent quand une source arrive ou part

    const auto period = std::chrono::nanoseconds(1'000'000'000LL / kFps);
    const auto t0 = std::chrono::steady_clock::now();
    auto nextFrame = t0;
    auto nextStats = t0;

    // Tally : PGM (rouge) à l'antenne, PVW (vert) en préparation (mode Pro), OFF aux autres.
    auto sendTally = [&] {
        std::lock_guard<std::mutex> lk(reg.mu);
        for (size_t i = 0; i < reg.cams.size(); ++i) {
            auto& c = reg.cams[i];
            if (c.media) continue;
            const std::string tally = int(i) == pgm ? "ZU TALLY PGM" : (cfg.pro && int(i) == pvw ? "ZU TALLY PVW" : "ZU TALLY OFF");
            if (c.main) c.main->sendControl(tally);
            if (c.proxy) c.proxy->sendControl(tally);
            if (lastTally[c.id] != tally) {
                lastTally[c.id] = tally;
                std::printf("[tally] %s -> %s\n", c.id.c_str(), tally.c_str() + 9);
            }
        }
    };
    int tallyPgm = -1, tallyPvw = -1;
    bool tallyPro = cfg.pro;

    auto finishTransition = [&] {
        if (tr.to >= 0) {
            const int old = pgm;
            pgm = tr.to;
            if (cfg.pro && tr.to == pvw) pvw = old;   // Pro : PREVIEW reçoit l'ancien PROGRAM
        }
        tr = Transition{};
    };
    auto startAuto = [&](int to, int frames) {
        if (to == pgm || tr.active()) return;
        tr = Transition{};
        tr.from = pgm;
        tr.to = to;
        tr.autoRun = true;
        tr.frames = std::max(1, frames);
    };
    auto cut = [&] {   // Pro : échange PREVIEW et PROGRAM
        if (!tr.active()) std::swap(pgm, pvw);
    };
    auto toggleRec = [&] {
        if (rec.active()) rec.stop();
        else if (!rec.start(gpu, opt, opt.outDir)) status = L"Enregistrement impossible";
    };
    auto addMediaDialog = [&] {
        const std::wstring f = pickFile(hwnd, L"Médias (vidéos, images)\0*.mp4;*.mov;*.mkv;*.ts;*.m4v;*.avi;*.wmv;*.png;*.jpg;*.jpeg;*.bmp;*.gif\0Tous les fichiers\0*.*\0",
                                        L"Ajouter un média");
        if (!f.empty() && !addMediaFile(gpu, reg, f)) status = L"Média illisible";
    };
    auto pickLogo = [&] {
        const std::wstring f = pickFile(hwnd, L"Images\0*.png;*.jpg;*.jpeg;*.bmp\0", L"Choisir le logo (PNG transparent conseillé)");
        if (f.empty()) return;
        Picture p;
        if (loadPicture(gpu, f, p)) { logo = p; cfg.logoPath = f; cfg.save(); logoOn = true; }
        else status = L"Logo illisible";
    };

    std::thread watchdog([] {
        int64_t last = -1;
        int stuck = 0;
        while (!gQuit) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            const int64_t f = gFrameNo;
            if (f == last) { if (++stuck == 4) std::printf("[garde] image bloquée à l'étape %d\n", gStage.load()); }
            else stuck = 0;
            last = f;
        }
    });
    watchdog.detach();

    while (!gQuit) {
        ++gFrameNo;
        gStage = 1;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        std::this_thread::sleep_until(nextFrame);
        nextFrame += period;
        if (std::chrono::steady_clock::now() > nextFrame + period * 3) nextFrame = std::chrono::steady_clock::now();   // après une boîte de dialogue

        // --- instantané des sources (pointeurs partagés : aucune copie de pixels)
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
        auto indexOf = [&](const std::string& id, int fallback) {
            for (int i = 0; i < n; ++i) if (cams[size_t(i)].id == id) return i;
            return std::clamp(fallback, 0, std::max(0, n - 1));
        };
        if (n && !tr.active()) {
            pgm = pgmId.empty() ? std::clamp(pgm, 0, n - 1) : indexOf(pgmId, pgm);
            pvw = pvwId.empty() ? std::clamp(pvw, 0, n - 1) : indexOf(pvwId, pvw);
            if (n > 1 && pvw == pgm) pvw = (pgm + 1) % n;
        }
        const auto tiles = tileRects(n, cfg.pro);
        const RECT addTile = tiles.back();

        gStage = 2;
        // --- événements
        for (const Ev& e : std::exchange(gEvents, {})) {
            const bool pro = cfg.pro;
            if (e.type == Ev::Drop) { if (!addMediaFile(gpu, reg, e.file)) status = L"Média illisible"; continue; }
            if (e.type == Ev::Char) {
                if (!focus) continue;
                std::wstring& s = focus == 1 ? cfg.titleName : cfg.titleRole;
                if (e.code == 8) { if (!s.empty()) s.pop_back(); }
                else if (e.code == 13 || e.code == 27) { focus = 0; cfg.save(); }
                else if (e.code == 9) focus = focus == 1 ? 2 : 1;
                else if (e.code >= 32 && s.size() < 60) s.push_back(wchar_t(e.code));
                titleDirty = true;
                continue;
            }
            if (e.type == Ev::Key) {
                if (focus) continue;   // la saisie du titre a priorité
                const UINT k = e.code;
                if (k >= '1' && k <= '9' && int(k - '1') < n) {
                    const int i = int(k - '1');
                    if (!pro) { if (simpleFade) startAuto(i, 15); else if (!tr.active()) pgm = i; }
                    else if (e.ctrl) { if (!tr.active()) pgm = i; }   // Ctrl+chiffre : CUT direct
                    else pvw = i;
                } else if (k == 'R' && e.ctrl) toggleRec();
                else if (k == VK_SPACE && pro) cut();
                else if (k == VK_RETURN && pro) startAuto(pvw, cfg.autoMs * kFps / 1000);
                else if (k == 'L' && e.ctrl) { if (logo.texture) logoOn = !logoOn; }
                else if (k == 'T' && e.ctrl) titleOn = !titleOn;
                continue;
            }
            const int x = e.x, y = e.y;
            if (e.type == Ev::Down) {
                if (focus && !inside(kPName, x, y) && !inside(kPRole, x, y)) { focus = 0; cfg.save(); }
                if (inside(kModeSimple, x, y)) { cfg.pro = false; cfg.save(); continue; }
                if (inside(kModePro, x, y)) { cfg.pro = true; cfg.save(); continue; }
                if (inside(addTile, x, y)) { addMediaDialog(); continue; }
                bool hit = false;
                for (int i = 0; i < n && !hit; ++i) {
                    const RECT& r = tiles[size_t(i)];
                    if (!inside(r, x, y)) continue;
                    hit = true;
                    if (cams[size_t(i)].media && x > r.right - 34 && y < r.top + 34) {   // ✕ : retirer le média
                        if (!tr.active()) {
                            reg.remove(size_t(i));
                            if (i == pgm) pgmId.clear();
                            if (i == pvw) pvwId.clear();
                        }
                        break;
                    }
                    if (!pro) { if (simpleFade) startAuto(i, 15); else if (!tr.active()) pgm = i; }
                    else if (e.dbl) { if (!tr.active()) pgm = i; }   // double appui : CUT direct
                    else pvw = i;
                }
                if (hit) continue;
                if (!pro) {
                    if (inside(kSBtnCut, x, y)) simpleFade = false;
                    else if (inside(kSBtnFade, x, y)) simpleFade = true;
                    else if (inside(kSRec, x, y)) toggleRec();
                    else if (inside(kSLogo, x, y)) { if (logo.texture) logoOn = !logoOn; else pickLogo(); }
                    else if (inside(kSTitle, x, y)) titleOn = !titleOn;
                } else {
                    if (inside(kPCut, x, y)) cut();
                    else if (inside(kPAuto, x, y)) startAuto(pvw, cfg.autoMs * kFps / 1000);
                    else if (inside(kPDur, x, y)) { cfg.autoMs = cfg.autoMs >= 2000 ? 500 : cfg.autoMs == 500 ? 1000 : 2000; cfg.save(); }
                    else if (inside(grow(kPTbar, 24), x, y)) {
                        if (!tr.autoRun && pvw != pgm && n > 1) {
                            tr = Transition{};
                            tr.from = pgm; tr.to = pvw; tr.manual = true;
                            tr.t = std::clamp(float(y - kPTbar.top) / float(kPTbar.bottom - kPTbar.top), 0.f, 1.f);
                        }
                    }
                    else if (inside(kPRec, x, y)) toggleRec();
                    else if (inside(kPLogo, x, y)) { if (logo.texture) logoOn = !logoOn; else pickLogo(); }
                    else if (inside(kPLogoPick, x, y)) pickLogo();
                    else if (inside(kPTitle, x, y)) titleOn = !titleOn;
                    else if (inside(kPName, x, y)) focus = 1;
                    else if (inside(kPRole, x, y)) focus = 2;
                }
            } else if (e.type == Ev::Move && tr.manual) {
                tr.t = std::clamp(float(y - kPTbar.top) / float(kPTbar.bottom - kPTbar.top), 0.f, 1.f);
                if (tr.t >= 0.995f) finishTransition();
            } else if (e.type == Ev::Up && tr.manual) {
                if (tr.t >= 0.5f) finishTransition();   // relâchée au-delà de la moitié : la transition s'achève
                else tr = Transition{};                 // sinon retour au PROGRAM
            }
        }
        // les retraits de médias ne prennent effet qu'à l'image suivante : on revalide les indices
        if (n) {
            pgm = std::clamp(pgm, 0, n - 1);
            pvw = std::clamp(pvw, 0, n - 1);
            pgmId = cams[size_t(pgm)].id;
            pvwId = cams[size_t(pvw)].id;
        }
        if (tr.active() && (tr.from >= n || tr.to >= n)) tr = Transition{};
        if (pgm != tallyPgm || pvw != tallyPvw || cfg.pro != tallyPro) {   // tally immédiat
            tallyPgm = pgm; tallyPvw = pvw; tallyPro = cfg.pro;
            sendTally();
        }
        const bool pro = cfg.pro;

        gStage = 3;
        // --- titre (bas de l'image) : redessiné seulement quand le texte change
        if (titleDirty) {
            titleUi.begin();
            titleUi.clear(Color{0, 0, 0, 0});
            const float L = 120, B = 960;
            titleUi.fill(rf(L, B - 150, L + 900, B), Color{0.06f, 0.07f, 0.09f, 0.82f}, 10);
            titleUi.fill(rf(L, B - 150, L + 12, B), colors::red);
            titleUi.text(cfg.titleName, rf(L + 40, B - 140, L + 890, B - 72), Font::Title, colors::text);
            titleUi.text(cfg.titleRole, rf(L + 40, B - 70, L + 890, B - 20), Font::Large, colors::dim);
            titleUi.end();
            titleDirty = false;
        }
        logoA = std::clamp(logoA + (logoOn && logo.texture ? 0.2f : -0.2f), 0.f, 1.f);
        titleA = std::clamp(titleA + (titleOn ? 0.2f : -0.2f), 0.f, 1.f);

        gStage = 4;
        // --- PROGRAM : une source ou le mélange de deux, puis les incrustations
        if (tr.autoRun) {
            tr.t = std::min(1.f, float(tr.step + 1) / float(tr.frames));
            if (++tr.step > tr.frames) finishTransition();
        }
        const FramePtr cur = n ? pgmFrames[size_t(pgm)] : nullptr;
        if (tr.active() && tr.t > 0) {
            comp.clear(mixA.Get());
            comp.clear(mixB.Get());
            if (pgmFrames[size_t(tr.from)]) comp.blit(*pgmFrames[size_t(tr.from)], mixA.Get(), RECT{0, 0, W, H});
            if (pgmFrames[size_t(tr.to)]) comp.blit(*pgmFrames[size_t(tr.to)], mixB.Get(), RECT{0, 0, W, H});
            quad.draw(mixA.Get(), comp.program(), RECT{0, 0, W, H}, 1.f);
            quad.draw(mixB.Get(), comp.program(), RECT{0, 0, W, H}, tr.t);
        } else {
            comp.clear(comp.program());
            if (cur) comp.blit(*cur, comp.program(), RECT{0, 0, W, H});
        }
        if (logoA > 0 && logo.texture) {
            const int lw = 240, lh = std::max(1, lw * logo.height / std::max(1, logo.width));
            quad.draw(logo.texture.Get(), comp.program(), RECT{W - 64 - lw, 56, W - 64, 56 + lh}, logoA);
        }
        if (titleA > 0) quad.draw(titleTex.Get(), comp.program(), RECT{0, 0, W, H}, titleA);
        if (rec.active()) {
            ID3D11Texture2D* target = nv12Ring[size_t(ringPos)].Get();
            ringPos = (ringPos + 1) % int(nv12Ring.size());
            comp.toNv12(comp.program(), target);
            rec.enc->submit(target, rec.frames * 90000 / kFps);
            ++rec.frames;
        }

        gStage = 5;
        // --- audio de la source à l'antenne (AFV) : écoute et enregistrement ; celui des autres est jeté
        for (int i = 0; i < n; ++i) {
            if (!cams[size_t(i)].main) continue;
            auto packets = cams[size_t(i)].main->takeAudio();
            if (i != pgm) continue;
            if (monitorCam != pgm) { monitor.reset(); monitorCam = pgm; }
            for (auto& a : packets) monitor.push(a.adts.data(), a.adts.size());
            if (!rec.active() || !cur) continue;
            const int64_t off = (rec.frames - 1) * 90000 / kFps - cur->pts90k;
            if (rec.audioCam != pgm || std::llabs(off - rec.audioOffset) > 45000) { rec.audioOffset = off; rec.audioCam = pgm; }
            std::lock_guard<std::mutex> lk(rec.muxMu);
            for (auto& a : packets) {
                const int64_t pts = a.pts90k + rec.audioOffset;
                if (pts < 0 || pts <= rec.lastAudioPts) continue;
                rec.mux->writeAudio(a.adts.data(), a.adts.size(), pts);
                rec.lastAudioPts = pts;
            }
        }

        gStage = 6;
        // --- interface : fond + PROGRAM (3D), habillage (Direct2D), images des sources (processeur vidéo)
        const RECT pgmRect = pro ? kPPgm : kSPgm;
        comp.clear(uiTex.Get(), colors::bg.r, colors::bg.g, colors::bg.b);
        quad.draw(comp.program(), uiTex.Get(), pgmRect, 1.f);
        ui.begin();
        ui.fill(rf(0, 0, W, 72), colors::panel);
        ui.text(L"ZU", rf(32, 0, 120, 72), Font::Title, colors::text);
        ui.text(L"Régie", rf(120, 0, 290, 72), Font::Normal, colors::dim);
        ui.fill(rf(kModeSimple), pro ? colors::panelHi : kBlue, 8);
        ui.text(L"Simple", rf(kModeSimple), Font::Normal, colors::text, Align::Center);
        ui.fill(rf(kModePro), pro ? kBlue : colors::panelHi, 8);
        ui.text(L"Pro", rf(kModePro), Font::Normal, colors::text, Align::Center);
        if (rec.active()) {
            const auto secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - rec.started).count();
            ui.dot(820, 36, 12, colors::red);
            ui.text(L"REC " + hms(secs), rf(842, 0, 1100, 72), Font::Large, colors::red);
        } else {
            ui.text(status, rf(700, 0, 1160, 72), Font::Normal, colors::dim, Align::Center);
        }
        ui.text(L"Caméras → " + widen(ip) + L"  ·  ports " + portsText, rf(1200, 0, 1888, 72), Font::Normal, colors::dim, Align::Right);

        auto toggle = [&](const RECT& r, const std::wstring& label, bool on) {
            ui.fill(rf(r), on ? colors::red : colors::panelHi, 10);
            ui.text(label + (on ? L"  ●" : L"  ○"), rf(r), Font::Normal, colors::text, Align::Center);
        };
        auto button = [&](const RECT& r, const std::wstring& label, bool selected) {
            ui.fill(rf(r), selected ? colors::panelHi : colors::panel, 10);
            ui.frame(rf(r), selected ? colors::text : colors::panelHi, 2, 10);
            ui.text(label, rf(r), Font::Normal, colors::text, Align::Center);
        };

        if (!pro) {
            ui.frame(rf(grow(kSPgm, 3)), colors::red, 4);
            ui.text(L"PROGRAM", rf(40, 96, 290, 140), Font::Large, colors::red);
            ui.text(n ? cams[size_t(pgm)].name : L"—", rf(40, 150, 300, 210), Font::Large, colors::text);
            ui.text(L"Transition", rf(40, 250, 290, 290), Font::Normal, colors::dim);
            button(kSBtnCut, L"Coupe", !simpleFade);
            button(kSBtnFade, L"Fondu 0,5 s", simpleFade);
            ui.text(L"Incrustations", rf(40, 515, 290, 550), Font::Normal, colors::dim);
            toggle(kSLogo, logo.texture ? L"LOGO" : L"LOGO…", logoOn);
            toggle(kSTitle, L"TITRE", titleOn);
            ui.text(L"Texte du titre : mode Pro", rf(40, 708, 300, 736), Font::Small, colors::dim);
            ui.fill(rf(kSRec), rec.active() ? colors::red : colors::panelHi, 12);
            ui.text(rec.active() ? L"■  ARRÊTER" : L"●  ENREGISTRER", rf(kSRec), Font::Large, colors::text, Align::Center);
            ui.text(L"Fichiers :", rf(1630, 250, 1880, 280), Font::Small, colors::dim);
            ui.text(outDirShort, rf(1630, 278, 1900, 306), Font::Small, colors::dim);
            ui.text(widen(monitor.status()), rf(1630, 330, 1900, 358), Font::Small, colors::dim);
            ui.text(L"Ctrl+R : enregistrer", rf(1630, 380, 1900, 408), Font::Small, colors::dim);
            ui.text(L"Ctrl+L : logo  ·  Ctrl+T : titre", rf(1630, 406, 1900, 434), Font::Small, colors::dim);
        } else {
            ui.text(L"PREVIEW", rf(40, 76, 400, 110), Font::Large, colors::green);
            ui.text(n ? cams[size_t(pvw)].name : L"", rf(400, 76, 840, 110), Font::Normal, colors::text, Align::Right);
            ui.text(L"PROGRAM", rf(1080, 76, 1440, 110), Font::Large, colors::red);
            ui.text(n ? cams[size_t(pgm)].name : L"", rf(1440, 76, 1880, 110), Font::Normal, colors::text, Align::Right);
            ui.fill(rf(kPPvw), colors::black);
            ui.frame(rf(grow(kPPvw, 3)), colors::green, 4);
            ui.frame(rf(grow(kPPgm, 3)), colors::red, 4);
            button(kPCut, L"CUT", false);
            ui.fill(rf(kPAuto), tr.autoRun ? colors::red : colors::panel, 10);
            ui.frame(rf(kPAuto), colors::panelHi, 2, 10);
            ui.text(L"AUTO", rf(kPAuto), Font::Normal, colors::text, Align::Center);
            ui.fill(rf(kPTbar), colors::panel, 6);
            ui.frame(rf(kPTbar), colors::panelHi, 2, 6);
            const float ty = float(kPTbar.top) + (tr.active() ? tr.t : 0.f) * float(kPTbar.bottom - kPTbar.top);
            ui.fill(rf(float(kPTbar.left) - 22, ty - 12, float(kPTbar.right) + 22, ty + 12), tr.active() ? colors::red : colors::text, 6);
            ui.text(L"T-BAR", rf(870, 270, 1050, 294), Font::Small, colors::dim, Align::Center);
            button(kPDur, L"Fondu " + fmt(L"%.1f s", cfg.autoMs / 1000.0), false);
            toggle(kPLogo, L"LOGO", logoOn);
            button(kPLogoPick, logo.texture ? L"Changer…" : L"Choisir…", false);
            toggle(kPTitle, L"TITRE", titleOn);
            auto field = [&](const RECT& r, const std::wstring& s, bool f) {
                ui.fill(rf(r), colors::panel, 8);
                ui.frame(rf(r), f ? kBlue : colors::panelHi, 2, 8);
                ui.text(s + (f ? L"|" : L""), rf(float(r.left) + 14, float(r.top), float(r.right) - 10, float(r.bottom)), Font::Normal, colors::text);
            };
            field(kPName, cfg.titleName, focus == 1);
            field(kPRole, cfg.titleRole, focus == 2);
            ui.fill(rf(kPRec), rec.active() ? colors::red : colors::panelHi, 12);
            ui.text(rec.active() ? L"■  ARRÊTER" : L"●  ENREGISTRER", rf(kPRec), Font::Large, colors::text, Align::Center);
            ui.text(L"SOURCES", rf(40, 664, 400, 694), Font::Normal, colors::dim);
            ui.text(L"Appui : PREVIEW  ·  double appui : CUT direct  ·  Espace : CUT  ·  Entrée : AUTO  ·  glisser des fichiers ici pour les ajouter",
                    rf(400, 664, 1880, 694), Font::Small, colors::dim, Align::Right);
            ui.fill(rf(0, 1010, W, H), colors::panel);
            ui.text(L"AUDIO   suit la source à l'antenne (AFV)   ·   " + widen(monitor.status()), rf(40, 1010, 1200, H), Font::Normal, colors::dim);
            ui.text(L"Enregistrements : " + outDirShort, rf(1200, 1010, 1880, H), Font::Normal, colors::dim, Align::Right);
        }

        if (!n) {
            ui.text(L"En attente des caméras : sur le téléphone (Zu Camera), choisir cette régie puis DÉMARRER.  ·  ＋ pour ajouter une vidéo ou une image.",
                    rf(0, float(addTile.bottom) + 16, W, float(addTile.bottom) + 56), Font::Normal, colors::dim, Align::Center);
            ui.text(L"En attente d'une image…", rf(pgmRect), Font::Large, colors::dim, Align::Center);
        }
        for (int i = 0; i < n; ++i) {
            const RECT& r = tiles[size_t(i)];
            const auto& c = cams[size_t(i)];
            const bool live = i == pgm, prev = pro && i == pvw;
            ui.fill(rf(r), colors::black);
            if (live) ui.frame(rf(grow(r, 4)), colors::red, 6);
            else if (prev) ui.frame(rf(grow(r, 4)), colors::green, 6);
            const float y = float(r.bottom) + 6;
            ui.text(std::to_wstring(i + 1) + L"  " + c.name, rf(float(r.left), y, float(r.right), y + 30), Font::Normal,
                    live ? colors::red : prev ? colors::green : colors::text);
            std::wstring line;
            Color lc = colors::dim;
            if (c.media) {
                line = c.video ? L"▶ " + mmss(c.video->positionS()) + L" / " + mmss(c.video->durationS()) : L"image";
            } else {
                const bool connected = c.main ? c.main->isConnected() : (c.proxy && c.proxy->isConnected());
                if (!connected) { line = L"déconnectée"; lc = colors::amber; }
                else {
                    line = fmt(L"%.0f i/s", c.stats.decodeFps) + fmt(L" · %.1f Mb/s", c.stats.inputMbps);
                    if (c.rttMs >= 0) line += fmt(L" · RTT %.0f ms", c.rttMs);
                    if (c.stats.decodeFps < 25 || c.rttMs > 150) lc = colors::amber;
                }
            }
            ui.text(line, rf(float(r.left), y + 30, float(r.right), y + 56), Font::Small, lc);
        }
        ui.fill(rf(addTile), colors::panel, 8);
        ui.frame(rf(addTile), colors::panelHi, 2, 8);
        ui.text(L"＋", rf(float(addTile.left), float(addTile.top), float(addTile.right), float(addTile.bottom) - 30), Font::Title, colors::dim, Align::Center);
        ui.text(L"Média", rf(float(addTile.left), float(addTile.bottom) - 50, float(addTile.right), float(addTile.bottom) - 10), Font::Normal, colors::dim, Align::Center);
        ui.end();
        for (int i = 0; i < n; ++i)
            if (tileFrames[size_t(i)]) comp.blit(*tileFrames[size_t(i)], uiTex.Get(), tiles[size_t(i)]);
        if (pro && n && pgmFrames[size_t(pvw)]) comp.blit(*pgmFrames[size_t(pvw)], uiTex.Get(), kPPvw);
        bool anyMedia = false;
        for (auto& c : cams) anyMedia |= c.media;
        if (anyMedia) {   // croix de retrait par-dessus les images des médias
            ui.begin();
            for (int i = 0; i < n; ++i) {
                if (!cams[size_t(i)].media) continue;
                const RECT& r = tiles[size_t(i)];
                const D2D1_RECT_F x = rf(float(r.right) - 32, float(r.top) + 2, float(r.right) - 2, float(r.top) + 32);
                ui.fill(x, Color{0, 0, 0, 0.6f}, 6);
                ui.text(L"✕", x, Font::Small, colors::text, Align::Center);
            }
            ui.end();
        }

        gStage = 7;
        {
            ComPtr<ID3D11Texture2D> back;
            swap->GetBuffer(0, IID_PPV_ARGS(&back));
            gpu.ctx->CopyResource(back.Get(), uiTex.Get());
            swap->Present(1, 0);
        }

        if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
        gStage = 8;
        // --- chaque seconde : statistiques, tally répété (une caméra qui se reconnecte retrouve son état)
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextStats) {
            nextStats = now + std::chrono::seconds(1);
            const double t = std::chrono::duration<double>(now - t0).count();
            sendTally();
            std::lock_guard<std::mutex> lk(reg.mu);
            for (auto& c : reg.cams) {
                if (c.main) { c.stats = c.main->snapshot(); c.rttMs = parseRtt(c.stats.transport); }
                if (c.proxy) c.proxy->snapshot();
                if (csv.is_open() && !c.media)
                    csv << t << ",\"" << c.id << "\"," << c.stats.decodeFps << ',' << c.stats.inputMbps << ',' << c.stats.ccErrors << ','
                        << c.rttMs << ',' << c.stats.arrivalLagMs << ',' << (rec.active() ? 1 : 0) << '\n';
            }
            if (csv.is_open()) csv.flush();
        }
    }

    std::printf("Arrêt...\n");
    cfg.save();
    rec.stop();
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
