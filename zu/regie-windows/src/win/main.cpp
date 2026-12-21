// Zu Régie v0.2 — régie Windows, modes Simple et Pro.
//
// Réception SRT des caméras Zu Camera + médias (vidéos, images) -> décodage GPU -> PROGRAM
// (coupe, fondu, AUTO, T-BAR) + logo et titre incrustés -> enregistrement H.264 matériel avec l'audio.
// Interfaces : maquettes « Zu Desktop — Windows » 02 (Régie PRO) et 03 (Régie SIMPLE).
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

struct QuickTitle { std::wstring name, role; };
struct Scene { std::wstring name, source; bool title = false; };   // un plan nommé : une source (+ titre)

enum Trans { kCut, kFade, kWipe, kSlide, kZoom, kStinger, kTransCount };
const wchar_t* const kTransNames[kTransCount] = {L"CUT", L"FADE", L"WIPE", L"SLIDE", L"ZOOM", L"STINGER"};

struct Settings {
    bool pro = false;
    std::wstring project = L"Ma production";
    std::wstring titleName = L"Nom de l'intervenant", titleRole = L"Fonction";
    std::wstring logoPath, logoText = L"GLIS VISION";
    int autoMs = 800, trans = kFade, holdS = 0;
    bool afv = true;                 // le son suit la source à l'antenne ; sinon source fixe (console)
    std::wstring audioFixed;         // nom de la source fixe
    std::vector<QuickTitle> titles;
    std::vector<Scene> scenes;
    std::string path;

    static std::vector<std::wstring> split(const std::wstring& v) {
        std::vector<std::wstring> r;
        size_t a = 0;
        for (;;) {
            const size_t b = v.find(L'|', a);
            r.push_back(v.substr(a, b == std::wstring::npos ? std::wstring::npos : b - a));
            if (b == std::wstring::npos) break;
            a = b + 1;
        }
        return r;
    }

    void load(const std::string& p) {
        path = p;
        std::ifstream f(widen(p).c_str());
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = line.substr(0, eq);
            const std::wstring v = widen(line.substr(eq + 1));
            if (k == "mode") pro = v == L"pro";
            else if (k == "projet") project = v;
            else if (k == "titre_nom") titleName = v;
            else if (k == "titre_fonction") titleRole = v;
            else if (k == "logo") logoPath = v;
            else if (k == "logo_texte") logoText = v;
            else if (k == "auto_ms") autoMs = std::clamp(_wtoi(v.c_str()), 200, 5000);
            else if (k == "transition") trans = std::clamp(_wtoi(v.c_str()), 0, int(kTransCount) - 1);
            else if (k == "titre_duree") holdS = std::clamp(_wtoi(v.c_str()), 0, 600);
            else if (k == "son") afv = v != L"fixe";
            else if (k == "son_source") audioFixed = v;
            else if (k == "titre") { auto s = split(v); titles.push_back({s[0], s.size() > 1 ? s[1] : L""}); }
            else if (k == "scene") { auto s = split(v); scenes.push_back({s[0], s.size() > 1 ? s[1] : L"", s.size() > 2 && s[2] == L"1"}); }
        }
        if (trans == kStinger) trans = kFade;
        if (titles.empty()) titles.push_back({titleName, titleRole});
    }
    void save() const {
        std::ofstream f(widen(path).c_str());
        f << "mode=" << (pro ? "pro" : "simple") << "\n"
          << "projet=" << narrow(project) << "\n"
          << "titre_nom=" << narrow(titleName) << "\n"
          << "titre_fonction=" << narrow(titleRole) << "\n"
          << "logo=" << narrow(logoPath) << "\n"
          << "logo_texte=" << narrow(logoText) << "\n"
          << "auto_ms=" << autoMs << "\n"
          << "transition=" << trans << "\n"
          << "titre_duree=" << holdS << "\n"
          << "son=" << (afv ? "afv" : "fixe") << "\n"
          << "son_source=" << narrow(audioFixed) << "\n";
        for (auto& t : titles) f << "titre=" << narrow(t.name) << "|" << narrow(t.role) << "\n";
        for (auto& s : scenes) f << "scene=" << narrow(s.name) << "|" << narrow(s.source) << "|" << (s.title ? 1 : 0) << "\n";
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
    return CreateWindowExW(WS_EX_ACCEPTFILES, L"ZuRegie", L"Zu Régie v0.3", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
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
// D'après les maquettes « Zu Desktop — Windows » : 02 · Régie PRO et 03 · Régie SIMPLE.

namespace ui_colors {
constexpr Color card{0.085f, 0.09f, 0.105f};
constexpr Color line{0.17f, 0.18f, 0.21f};
constexpr Color field{0.045f, 0.05f, 0.06f};
constexpr Color btn{0.12f, 0.13f, 0.155f};
constexpr Color blue{0.20f, 0.44f, 1.0f};
constexpr Color blueDeep{0.10f, 0.16f, 0.32f};
constexpr Color redDeep{0.25f, 0.06f, 0.07f};
constexpr Color greenDeep{0.07f, 0.20f, 0.11f};
constexpr Color green{0.20f, 0.80f, 0.40f};
constexpr Color red{0.92f, 0.22f, 0.24f};
constexpr Color amber{0.97f, 0.66f, 0.15f};
constexpr Color white{0.93f, 0.94f, 0.96f};
constexpr Color navy{0.06f, 0.10f, 0.20f};
constexpr Color crimson{0.79f, 0.06f, 0.20f};
}  // namespace ui_colors

// --- barre du haut (commune)
const RECT kTop{0, 0, W, 60};
const RECT kModeBox{344, 12, 520, 48}, kModeSimple{348, 15, 432, 45}, kModePro{434, 15, 516, 45};
const RECT kProject{96, 0, 336, 60};

// --- PRO
const RECT kPScenes{10, 68, 270, 880}, kPAddScene{22, 826, 258, 868};
const RECT kPPvw{282, 96, 898, 443}, kPPgm{914, 96, 1530, 443};
const RECT kPTransBar{282, 454, 1530, 520};
const RECT kPCut{294, 462, 394, 512}, kPAuto{404, 462, 524, 512}, kPTrack{604, 482, 800, 492};
const RECT kPDur{1306, 466, 1386, 508}, kPFtb{1446, 466, 1518, 508};
const RECT kPMulti{282, 530, 1530, 880}, kPAddSource{1404, 538, 1518, 570};
const RECT kPRight{1542, 68, 1910, 880};
const RECT kPAudio{10, 892, 1910, 1004};
const RECT kPMacros{10, 1014, 1910, 1072};
RECT transTypeRect(int i) {
    static const int xs[kTransCount + 1] = {820, 884, 958, 1032, 1112, 1190, 1296};
    return RECT{xs[i], 466, xs[i + 1] - 6, 508};
}
RECT tabRect(int i) {
    static const int xs[5] = {1556, 1652, 1736, 1826, 1906};
    return RECT{xs[i], 74, xs[i + 1] - 6, 114};
}
RECT sceneRow(int i) { return RECT{22, 120 + i * 52, 258, 166 + i * 52}; }
std::vector<RECT> proTiles(int n) {
    std::vector<RECT> v;
    const int w = 194, h = 109;
    for (int i = 0; i < std::min(n, 12); ++i) {
        const int x = 294 + (i % 6) * (w + 12), y = 580 + (i / 6) * 150;
        v.push_back(RECT{x, y, x + w, y + h});
    }
    return v;
}
// Panneau de droite : onglet Couches
const RECT kCLogoRow{1556, 152, 1896, 196}, kCTitleRow{1556, 202, 1896, 246}, kCSrcRow{1556, 252, 1896, 296};
const RECT kCName{1556, 370, 1896, 414}, kCRole{1556, 446, 1896, 490};
const RECT kCAnim{1556, 506, 1722, 550}, kCHold{1730, 506, 1896, 550};
const RECT kCLogoText{1556, 620, 1896, 664}, kCLogoPick{1556, 676, 1896, 720};
// onglet Titres
RECT qtName(int i) { return RECT{1556, 154 + i * 96, 1790, 192 + i * 96}; }
RECT qtRole(int i) { return RECT{1556, 196 + i * 96, 1790, 230 + i * 96}; }
RECT qtGo(int i) { return RECT{1798, 154 + i * 96, 1896, 230 + i * 96}; }
// onglet Médias
const RECT kMImport{1556, 130, 1896, 174};
RECT mediaRow(int i) { return RECT{1556, 190 + i * 56, 1896, 240 + i * 56}; }
// audio
const RECT kAfv{22, 926, 150, 960}, kPfl{22, 966, 150, 998};
RECT stripRect(int i) { return RECT{164 + i * 118, 898, 274 + i * 118, 998}; }
const RECT kMaster{1790, 898, 1900, 998};
// macros
const RECT kMacro[3] = {{112, 1022, 352, 1064}, {362, 1022, 532, 1064}, {542, 1022, 682, 1064}};

// --- SIMPLE
const RECT kSPgm{24, 104, 1264, 801};
const RECT kSLogo{1310, 150, 1878, 206}, kSTitle{1310, 218, 1878, 274};
const RECT kSName{1310, 318, 1878, 362}, kSRole{1310, 398, 1878, 442}, kSLogoPick{1310, 454, 1878, 490};
const RECT kSAudioSrc{1310, 584, 1878, 632};
const RECT kSRec{1288, 846, 1900, 940}, kSLive{1288, 956, 1900, 1036};
std::vector<RECT> simpleTiles(int count) {   // count = sources + case « Ajouter »
    std::vector<RECT> v;
    const int w = 198, h = 111;
    for (int i = 0; i < std::min(count, 12); ++i) {
        const int x = 24 + (i % 6) * (w + 10), y = 840 + (i / 6) * 121;
        v.push_back(RECT{x, y, x + w, y + h});
    }
    return v;
}

// ---------------------------------------------------------------- transitions

struct Transition {
    int from = -1, to = -1;   // indices de sources
    float t = 0;              // 0 = from seul, 1 = to seul
    bool autoRun = false, manual = false;
    int step = 0, frames = 15;
    int type = kFade;
    bool active() const { return from >= 0 && to >= 0 && (autoRun || manual); }
};

double cpuPercent() {   // charge du processeur depuis l'appel précédent
    static ULONGLONG pi = 0, pk = 0, pu = 0;
    FILETIME i, k, u;
    if (!GetSystemTimes(&i, &k, &u)) return 0;
    auto v = [](FILETIME f) { return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    const ULONGLONG di = v(i) - pi, dk = v(k) - pk, du = v(u) - pu;
    pi = v(i); pk = v(k); pu = v(u);
    const ULONGLONG total = dk + du;
    return total ? 100.0 * double(total - di) / double(total) : 0;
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
    std::printf("Zu Régie v0.3 — GPU : %s\n", gpu.adapterName.c_str());
    Compositor comp;
    if (!comp.init(gpu, W, H)) return fatal(L"Initialisation du compositeur impossible.");
    auto uiTex = comp.createBgra(), mixA = comp.createBgra(), mixB = comp.createBgra(), titleTex = comp.createBgra(),
         badgeTex = comp.createBgra(), blackTex = comp.createBgra(), chromeTex = comp.createBgra();
    Ui ui, over, titleUi, badgeUi;   // ui : décor (chromeTex, redessiné ~10 fois/s) ; over : étiquettes sur les vidéos (chaque image)
    Quad quad;
    if (!uiTex || !mixA || !mixB || !titleTex || !badgeTex || !blackTex || !chromeTex || !ui.init(gpu, chromeTex.Get()) || !over.init(gpu, uiTex.Get()) || !titleUi.init(gpu, titleTex.Get()) ||
        !badgeUi.init(gpu, badgeTex.Get()) || !quad.init(gpu))
        return fatal(L"Initialisation de l'interface impossible.");
    comp.clear(blackTex.Get());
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
    Transition tr;
    bool logoOn = false, titleOn = false, ftb = false;
    float logoA = 0, titleA = 0, ftbA = 0;   // opacités animées
    int pendingTitle = -1;           // scène : titre affiché (1) ou retiré (0) quand elle passe à l'antenne
    auto titleSince = std::chrono::steady_clock::now();
    bool titleDirty = true, badgeDirty = true;
    int focus = 0;                   // champ de texte actif (voir focusText)
    int tab = 0;                     // panneau de droite : 0 Couches, 1 Titres, 2 Médias, 3 Replay
    int soloIdx = -1;                // S : écoute d'une source au casque (n'affecte pas l'enregistrement)
    std::map<std::wstring, bool> mutedSrc;
    std::map<std::string, std::unique_ptr<AudioMonitor>> meters;
    std::map<std::string, float> levels;   // dBFS lissé par source
    float masterDb = -90;
    Recorder rec;
    AudioMonitor monitor;
    int monitorCam = -1;
    int ringPos = 0;
    std::map<std::string, std::string> lastTally;
    std::wstring status;
    auto statusUntil = std::chrono::steady_clock::now();
    std::string pgmId, pvwId;        // suivi par identifiant : les indices bougent quand une source arrive ou part
    int64_t lateFrames = 0;
    bool chromeDirty = true;
    int chromeCount = 0;
    double stageMs[9] = {}; int stageFrames = 0;   // profil : durée moyenne de chaque étape (journal toutes les 5 s)
    auto stageT = std::chrono::steady_clock::now();
    auto mark = [&](int s) { const auto t = std::chrono::steady_clock::now(); stageMs[s] += std::chrono::duration<double, std::milli>(t - stageT).count(); stageT = t; };
    double cpu = 0;
    int lastClickTile = -1;
    auto lastClickAt = std::chrono::steady_clock::now();

    const auto period = std::chrono::nanoseconds(1'000'000'000LL / kFps);
    const auto t0 = std::chrono::steady_clock::now();
    auto nextFrame = t0;
    auto nextStats = t0;

    auto say = [&](const std::wstring& s) { status = s; statusUntil = std::chrono::steady_clock::now() + std::chrono::seconds(5); };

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

    auto setTitle = [&](bool on) {
        if (on && !titleOn) titleSince = std::chrono::steady_clock::now();
        titleOn = on;
    };
    auto finishTransition = [&] {
        if (tr.to >= 0) {
            const int old = pgm;
            pgm = tr.to;
            if (cfg.pro && tr.to == pvw) pvw = old;   // Pro : PREVIEW reçoit l'ancien PROGRAM
            if (pendingTitle >= 0) { setTitle(pendingTitle == 1); pendingTitle = -1; }
        }
        tr = Transition{};
    };
    auto startTransition = [&](int to, int type, int ms) {
        if (to == pgm || tr.active() || to < 0) return;
        tr = Transition{};
        tr.from = pgm;
        tr.to = to;
        tr.type = type;
        tr.autoRun = true;
        tr.frames = std::max(1, ms * kFps / 1000);
        if (type == kCut) { tr.t = 1; finishTransition(); }
    };
    auto autoPvw = [&] { startTransition(pvw, cfg.trans, cfg.autoMs); };
    auto cut = [&] {   // Pro : échange PREVIEW et PROGRAM
        if (tr.active()) return;
        std::swap(pgm, pvw);
        if (pendingTitle >= 0) { setTitle(pendingTitle == 1); pendingTitle = -1; }
    };
    auto toggleRec = [&] {
        if (rec.active()) rec.stop();
        else if (!rec.start(gpu, opt, opt.outDir)) say(L"Enregistrement impossible");
    };
    auto addMediaDialog = [&] {
        const std::wstring f = pickFile(hwnd, L"Médias (vidéos, images)\0*.mp4;*.mov;*.mkv;*.ts;*.m4v;*.avi;*.wmv;*.png;*.jpg;*.jpeg;*.bmp;*.gif\0Tous les fichiers\0*.*\0",
                                        L"Ajouter un média");
        if (!f.empty() && !addMediaFile(gpu, reg, f)) say(L"Média illisible");
    };
    auto pickLogo = [&] {
        const std::wstring f = pickFile(hwnd, L"Images\0*.png;*.jpg;*.jpeg;*.bmp\0", L"Choisir le logo (PNG transparent conseillé)");
        if (f.empty()) return;
        Picture p;
        if (loadPicture(gpu, f, p)) { logo = p; cfg.logoPath = f; cfg.save(); logoOn = true; }
        else say(L"Logo illisible");
    };
    auto liveSoon = [&] { say(L"Diffusion YouTube / Facebook / SRT : arrive dans la prochaine version (v0.4)"); };
    // Texte en cours de saisie : 1 nom, 2 fonction, 3 projet, 4 texte du logo, 10+2i / 11+2i titres rapides
    auto focusText = [&]() -> std::wstring* {
        if (focus == 1) return &cfg.titleName;
        if (focus == 2) return &cfg.titleRole;
        if (focus == 3) return &cfg.project;
        if (focus == 4) return &cfg.logoText;
        if (focus >= 10) {
            const size_t i = size_t(focus - 10) / 2;
            if (i < cfg.titles.size()) return (focus - 10) % 2 ? &cfg.titles[i].role : &cfg.titles[i].name;
        }
        return nullptr;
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
        const auto nowF = std::chrono::steady_clock::now();
        if (nowF > nextFrame) ++lateFrames;
        if (nowF > nextFrame + period * 3) nextFrame = nowF;   // après une boîte de dialogue
        stageT = std::chrono::steady_clock::now();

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
        auto indexByName = [&](const std::wstring& name) {
            for (int i = 0; i < n; ++i) if (cams[size_t(i)].name == name) return i;
            return -1;
        };
        if (n && !tr.active()) {
            pgm = pgmId.empty() ? std::clamp(pgm, 0, n - 1) : indexOf(pgmId, pgm);
            pvw = pvwId.empty() ? std::clamp(pvw, 0, n - 1) : indexOf(pvwId, pvw);
            if (n > 1 && pvw == pgm) pvw = (pgm + 1) % n;
        }
        if (soloIdx >= n) soloIdx = -1;
        const bool proMode = cfg.pro;
        const auto tiles = proMode ? proTiles(n) : simpleTiles(n + 1);
        const int shown = std::min<int>(n, int(tiles.size()) - (proMode ? 0 : 1));
        const RECT addTile = proMode ? kPAddSource : tiles[size_t(std::min<int>(n, int(tiles.size()) - 1))];
        const int audioIdx = !n ? -1 : (cfg.afv ? pgm : std::max(0, indexByName(cfg.audioFixed) < 0 ? pgm : indexByName(cfg.audioFixed)));

        mark(1);
        gStage = 2;
        // --- événements
        auto pickSource = [&](int i, bool dbl) {
            if (!proMode) { startTransition(i, kFade, 500); return; }   // Simple : fondu de 0,5 s
            if (dbl) { if (!tr.active()) { pgm = i; if (pvw == i && n > 1) pvw = (i + 1) % n; } }   // double-clic : CUT direct
            else pvw = i;
        };
        auto runMacro = [&](int m) {
            if (m == 0) {   // INTRODUCTION : logo, enregistrement, puis AUTO vers la première caméra
                logoOn = true;
                if (!rec.active()) toggleRec();
                for (int i = 0; i < n; ++i) if (!cams[size_t(i)].media) { startTransition(i, cfg.trans == kCut ? kFade : cfg.trans, cfg.autoMs); break; }
                say(L"Macro INTRODUCTION");
            } else if (m == 1) {   // PAUSE : AUTO vers la première image (fond d'attente), sinon fondu au noir
                int img = -1;
                for (int i = 0; i < n; ++i) if (cams[size_t(i)].media && !cams[size_t(i)].video) { img = i; break; }
                if (img >= 0) startTransition(img, kFade, cfg.autoMs); else ftb = true;
                say(L"Macro PAUSE");
            } else {   // FIN : retire le titre, fondu au noir
                setTitle(false);
                ftb = true;
                say(L"Macro FIN");
            }
        };
        if (!gEvents.empty()) chromeDirty = true;
        for (const Ev& e : std::exchange(gEvents, {})) {
            if (e.type == Ev::Drop) { if (!addMediaFile(gpu, reg, e.file)) say(L"Média illisible"); continue; }
            if (e.type == Ev::Char) {
                std::wstring* s = focusText();
                if (!s) continue;
                if (e.code == 8) { if (!s->empty()) s->pop_back(); }
                else if (e.code == 13 || e.code == 27 || e.code == 9) { focus = 0; cfg.save(); }
                else if (e.code >= 32 && s->size() < 60) s->push_back(wchar_t(e.code));
                titleDirty = badgeDirty = true;
                continue;
            }
            if (e.type == Ev::Key) {
                if (focus) continue;   // la saisie de texte a priorité
                const UINT k = e.code;
                if (k >= '1' && k <= '9' && int(k - '1') < n) {
                    const int i = int(k - '1');
                    if (!proMode) startTransition(i, kFade, 500);
                    else if (e.ctrl) { if (!tr.active()) pgm = i; }   // Ctrl+chiffre : CUT direct
                    else pvw = i;
                } else if (k == 'R' && e.ctrl) toggleRec();
                else if (k == 'T' && e.ctrl) setTitle(!titleOn);
                else if (k == 'B') ftb = !ftb;
                else if (k == VK_SPACE && proMode) cut();
                else if (k == VK_RETURN && proMode) autoPvw();
                else if (k == VK_F1) runMacro(0);
                else if (k == VK_F2) runMacro(1);
                else if (k == VK_F12) runMacro(2);
                else if (k >= VK_F5 && k <= VK_F11 && proMode) {
                    const size_t s = k - VK_F5;
                    if (s < cfg.scenes.size()) {
                        const int i = indexByName(cfg.scenes[s].source);
                        if (i >= 0) { pvw = i; pendingTitle = cfg.scenes[s].title ? 1 : 0; }
                    }
                }
                continue;
            }
            const int x = e.x, y = e.y;
            if (e.type == Ev::Down) {
                const int prevFocus = focus;
                focus = 0;
                if (prevFocus) cfg.save();
                if (inside(kModeSimple, x, y)) { cfg.pro = false; cfg.save(); continue; }
                if (inside(kModePro, x, y)) { cfg.pro = true; cfg.save(); continue; }
                if (inside(kProject, x, y)) { focus = 3; continue; }
                if (inside(addTile, x, y)) { addMediaDialog(); continue; }
                bool hit = false;
                for (int i = 0; i < shown && !hit; ++i) {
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
                    // double-clic : Windows ou deux appuis rapprochés sur la même vignette
                    const auto now = std::chrono::steady_clock::now();
                    const bool dbl = e.dbl || (lastClickTile == i && now - lastClickAt < std::chrono::milliseconds(450));
                    lastClickTile = i;
                    lastClickAt = now;
                    pickSource(i, dbl);
                }
                if (hit) continue;
                if (!proMode) {
                    if (inside(kSRec, x, y)) toggleRec();
                    else if (inside(kSLive, x, y)) liveSoon();
                    else if (inside(kSLogo, x, y)) { if (logo.texture || !cfg.logoText.empty()) logoOn = !logoOn; else pickLogo(); }
                    else if (inside(kSLogoPick, x, y)) pickLogo();
                    else if (inside(kSTitle, x, y)) setTitle(!titleOn);
                    else if (inside(kSName, x, y)) focus = 1;
                    else if (inside(kSRole, x, y)) focus = 2;
                    else if (inside(kSAudioSrc, x, y)) {   // AFV -> chaque source en fixe -> AFV
                        std::vector<std::wstring> names;
                        for (auto& c : cams) if (c.main) names.push_back(c.name);
                        if (cfg.afv) { if (!names.empty()) { cfg.afv = false; cfg.audioFixed = names[0]; } }
                        else {
                            auto it = std::find(names.begin(), names.end(), cfg.audioFixed);
                            if (it == names.end() || it + 1 == names.end()) cfg.afv = true;
                            else cfg.audioFixed = *(it + 1);
                        }
                        cfg.save();
                    }
                    continue;
                }
                // --- PRO
                if (inside(kPCut, x, y)) cut();
                else if (inside(kPAuto, x, y)) autoPvw();
                else if (inside(kPFtb, x, y)) ftb = !ftb;
                else if (inside(kPDur, x, y)) {
                    static const int steps[] = {500, 800, 1000, 1500, 2000};
                    int j = 0;
                    while (j < 5 && steps[j] <= cfg.autoMs) ++j;
                    cfg.autoMs = steps[j % 5];
                    cfg.save();
                } else if (inside(grow(kPTrack, 18), x, y)) {
                    if (!tr.autoRun && pvw != pgm && n > 1) {
                        tr = Transition{};
                        tr.from = pgm; tr.to = pvw; tr.manual = true;
                        tr.type = cfg.trans == kCut ? kFade : cfg.trans;
                        tr.t = std::clamp(float(x - kPTrack.left) / float(kPTrack.right - kPTrack.left), 0.f, 1.f);
                    }
                } else if (inside(kPAddScene, x, y)) {
                    if (n) { cfg.scenes.push_back({cams[size_t(pvw)].name, cams[size_t(pvw)].name, titleOn}); cfg.save(); say(L"Scène créée depuis PREVIEW"); }
                } else if (inside(kPScenes, x, y)) {
                    for (size_t s = 0; s < cfg.scenes.size() && s < 13; ++s) {
                        const RECT r = sceneRow(int(s));
                        if (!inside(r, x, y)) continue;
                        if (x > r.right - 30) { cfg.scenes.erase(cfg.scenes.begin() + std::ptrdiff_t(s)); cfg.save(); break; }
                        const int i = indexByName(cfg.scenes[s].source);
                        if (i < 0) { say(L"Source de la scène absente"); break; }
                        pvw = i;
                        pendingTitle = cfg.scenes[s].title ? 1 : 0;
                        if (e.dbl) cut();
                        break;
                    }
                } else if (y >= 74 && y < 114 && x >= kPRight.left) {
                    for (int t = 0; t < 4; ++t) if (inside(tabRect(t), x, y)) tab = t;
                } else if (inside(kPTransBar, x, y)) {
                    for (int t = 0; t < kTransCount; ++t)
                        if (inside(transTypeRect(t), x, y)) {
                            if (t == kStinger) say(L"STINGER : choisir une vidéo de transition — prochaine version");
                            else { cfg.trans = t; cfg.save(); }
                        }
                } else if (inside(kPRight, x, y)) {
                    if (tab == 0) {
                        if (inside(kCLogoRow, x, y)) { if (logo.texture || !cfg.logoText.empty()) logoOn = !logoOn; else pickLogo(); }
                        else if (inside(kCTitleRow, x, y) || inside(kCAnim, x, y)) setTitle(!titleOn);
                        else if (inside(kCName, x, y)) focus = 1;
                        else if (inside(kCRole, x, y)) focus = 2;
                        else if (inside(kCHold, x, y)) { cfg.holdS = cfg.holdS == 0 ? 5 : cfg.holdS == 5 ? 8 : cfg.holdS == 8 ? 15 : 0; cfg.save(); }
                        else if (inside(kCLogoText, x, y)) focus = 4;
                        else if (inside(kCLogoPick, x, y)) pickLogo();
                    } else if (tab == 1) {
                        for (size_t i = 0; i < cfg.titles.size() && i < 7; ++i) {
                            if (inside(qtName(int(i)), x, y)) focus = 10 + int(i) * 2;
                            else if (inside(qtRole(int(i)), x, y)) focus = 11 + int(i) * 2;
                            else if (inside(qtGo(int(i)), x, y)) {
                                cfg.titleName = cfg.titles[i].name;
                                cfg.titleRole = cfg.titles[i].role;
                                titleDirty = true;
                                titleOn = false;   // relance l'animation d'entrée
                                titleA = 0;
                                setTitle(true);
                                cfg.save();
                            }
                        }
                        const RECT add{1556, 154 + int(std::min<size_t>(cfg.titles.size(), 7)) * 96, 1896, 194 + int(std::min<size_t>(cfg.titles.size(), 7)) * 96};
                        if (cfg.titles.size() < 7 && inside(add, x, y)) { cfg.titles.push_back({L"Nom", L"Fonction"}); cfg.save(); }
                    } else if (tab == 2) {
                        if (inside(kMImport, x, y)) addMediaDialog();
                        int row = 0;
                        for (int i = 0; i < n && row < 12; ++i) {
                            if (!cams[size_t(i)].media) continue;
                            if (inside(mediaRow(row), x, y)) pickSource(i, e.dbl);
                            ++row;
                        }
                    }
                } else if (inside(kPAudio, x, y)) {
                    if (inside(kAfv, x, y)) {
                        cfg.afv = !cfg.afv;
                        if (!cfg.afv && n) cfg.audioFixed = cams[size_t(pgm)].name;
                        cfg.save();
                    } else if (inside(kPfl, x, y)) soloIdx = -1;
                    int strip = 0;
                    for (int i = 0; i < n && strip < 13; ++i) {
                        if (!cams[size_t(i)].main) continue;
                        const RECT r = stripRect(strip++);
                        if (!inside(r, x, y)) continue;
                        if (y >= r.bottom - 34 && x < r.left + 56) mutedSrc[cams[size_t(i)].name] = !mutedSrc[cams[size_t(i)].name];
                        else if (y >= r.bottom - 34) soloIdx = soloIdx == i ? -1 : i;
                        else if (!cfg.afv) { cfg.audioFixed = cams[size_t(i)].name; cfg.save(); }
                    }
                    if (inside(kMaster, x, y) && y >= kMaster.bottom - 34) monitor.muted = !monitor.muted;
                } else if (inside(kPMacros, x, y)) {
                    for (int m = 0; m < 3; ++m) if (inside(kMacro[m], x, y)) runMacro(m);
                    if (x >= 1100) say(L"Intercom : prochaine version");
                }
            } else if (e.type == Ev::Move && tr.manual) {
                tr.t = std::clamp(float(x - kPTrack.left) / float(kPTrack.right - kPTrack.left), 0.f, 1.f);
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

        mark(2);
        gStage = 3;
        // --- titre (bas de l'image, bandeau rouge + fonction) et logo texte : redessinés quand le texte change
        if (titleDirty) {
            titleUi.begin();
            titleUi.clear(Color{0, 0, 0, 0});
            const float L = 120, top = 740;
            const float wn = titleUi.measure(cfg.titleName, Font::Huge), wr = titleUi.measure(cfg.titleRole, Font::Sub);
            const float w = std::min(1500.f, std::max(wn, wr) + 80);
            titleUi.fill(rf(L, top, L + w, top + 124), ui_colors::crimson);
            titleUi.text(cfg.titleName, rf(L + 40, top, L + w - 20, top + 124), Font::Huge, colors::text);
            if (!cfg.titleRole.empty()) {
                titleUi.fill(rf(L, top + 124, L + w, top + 220), Color{0.07f, 0.075f, 0.09f, 0.92f});
                titleUi.text(cfg.titleRole, rf(L + 40, top + 124, L + w - 20, top + 220), Font::Sub, colors::text);
            }
            titleUi.end();
            titleDirty = false;
        }
        if (badgeDirty) {
            badgeUi.begin();
            badgeUi.clear(Color{0, 0, 0, 0});
            if (!cfg.logoText.empty()) {
                const float w = badgeUi.measure(cfg.logoText, Font::Huge) + 64;
                badgeUi.fill(rf(W - 96 - w, 64, W - 96, 184), ui_colors::navy, 12);
                badgeUi.text(cfg.logoText, rf(W - 96 - w, 64, W - 96, 184), Font::Huge, colors::text, Align::Center);
            }
            badgeUi.end();
            badgeDirty = false;
        }
        if (titleOn && cfg.holdS > 0 && std::chrono::steady_clock::now() - titleSince > std::chrono::seconds(cfg.holdS)) titleOn = false;
        const bool hasLogo = logo.texture || !cfg.logoText.empty();
        logoA = std::clamp(logoA + (logoOn && hasLogo ? 0.2f : -0.2f), 0.f, 1.f);
        titleA = std::clamp(titleA + (titleOn ? 0.12f : -0.2f), 0.f, 1.f);
        ftbA = std::clamp(ftbA + (ftb ? 1.f : -1.f) / float(std::max(1, cfg.autoMs * kFps / 1000)), 0.f, 1.f);

        mark(3);
        gStage = 4;
        // --- PROGRAM : une source ou une transition entre deux, puis les incrustations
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
            const float t = tr.t;
            const auto ease = [](float v) { return v * v * (3 - 2 * v); };
            comp.clear(comp.program());
            if (tr.type == kWipe) {
                quad.draw(mixA.Get(), comp.program(), RECT{0, 0, W, H}, 1.f);
                const int wx = int(float(W) * t);
                if (wx > 0) quad.draw(mixB.Get(), comp.program(), RECT{0, 0, wx, H}, 1.f, 0, 0, t, 1);
            } else if (tr.type == kSlide) {
                const int off = int(float(W) * ease(t));
                quad.draw(mixA.Get(), comp.program(), RECT{-off, 0, W - off, H}, 1.f);
                quad.draw(mixB.Get(), comp.program(), RECT{W - off, 0, 2 * W - off, H}, 1.f);
            } else if (tr.type == kZoom) {
                quad.draw(mixA.Get(), comp.program(), RECT{0, 0, W, H}, 1.f);
                const float s = 0.2f + 0.8f * ease(t);
                const int zw = int(W * s), zh = int(H * s);
                quad.draw(mixB.Get(), comp.program(), RECT{(W - zw) / 2, (H - zh) / 2, (W + zw) / 2, (H + zh) / 2}, std::min(1.f, t * 2));
            } else {   // FADE (et T-BAR)
                quad.draw(mixA.Get(), comp.program(), RECT{0, 0, W, H}, 1.f);
                quad.draw(mixB.Get(), comp.program(), RECT{0, 0, W, H}, t);
            }
        } else {
            comp.clear(comp.program());
            if (cur) comp.blit(*cur, comp.program(), RECT{0, 0, W, H});
        }
        if (logoA > 0) {
            if (logo.texture) {
                const int lw = 300, lh = std::max(1, lw * logo.height / std::max(1, logo.width));
                quad.draw(logo.texture.Get(), comp.program(), RECT{W - 96 - lw, 64, W - 96, 64 + lh}, logoA);
            } else {
                quad.draw(badgeTex.Get(), comp.program(), RECT{0, 0, W, H}, logoA);
            }
        }
        if (titleA > 0) {   // entrée : volet de gauche à droite + fondu
            const float e = titleOn ? std::min(1.f, titleA * 1.2f) : 1.f;
            const int wx = std::max(1, int(float(W) * e));
            quad.draw(titleTex.Get(), comp.program(), RECT{0, 0, wx, H}, titleA, 0, 0, e, 1);
        }
        if (ftbA > 0) quad.draw(blackTex.Get(), comp.program(), RECT{0, 0, W, H}, ftbA);
        if (rec.active()) {
            ID3D11Texture2D* target = nv12Ring[size_t(ringPos)].Get();
            ringPos = (ringPos + 1) % int(nv12Ring.size());
            comp.toNv12(comp.program(), target);
            rec.enc->submit(target, rec.frames * 90000 / kFps);
            ++rec.frames;
        }

        mark(4);
        gStage = 5;
        // --- audio : vumètres de toutes les sources ; écoute et enregistrement de la source du son
        const int listenIdx = soloIdx >= 0 ? soloIdx : audioIdx;
        float masterPeak = -1;
        for (int i = 0; i < n; ++i) {
            const auto& c = cams[size_t(i)];
            if (!c.main) continue;
            auto packets = c.main->takeAudio();
            auto& m = meters[c.id];
            if (!m) { m = std::make_unique<AudioMonitor>(); m->playback = false; }
            for (auto& a : packets) m->push(a.adts.data(), a.adts.size());
            const float pk = m->takePeak();
            float& lv = levels[c.id];
            const float db = pk > 0 ? 20.f * std::log10(pk) : (pk == 0 ? -90.f : -90.f);
            lv = pk >= 0 ? std::max(db, lv - 1.2f) : std::max(-90.f, lv - 1.2f);
            const bool muted = mutedSrc[c.name];
            if (i == audioIdx && !muted && pk >= 0) masterPeak = std::max(masterPeak, pk);
            if (i == listenIdx) {
                if (monitorCam != i) { monitor.reset(); monitorCam = i; }
                if (!(muted && i == audioIdx && soloIdx < 0))
                    for (auto& a : packets) monitor.push(a.adts.data(), a.adts.size());
            }
            if (i != audioIdx || muted || !rec.active() || !pgmFrames[size_t(i)]) continue;
            const int64_t off = (rec.frames - 1) * 90000 / kFps - pgmFrames[size_t(i)]->pts90k;
            if (rec.audioCam != i || std::llabs(off - rec.audioOffset) > 45000) { rec.audioOffset = off; rec.audioCam = i; }
            std::lock_guard<std::mutex> lk(rec.muxMu);
            for (auto& a : packets) {
                const int64_t pts = a.pts90k + rec.audioOffset;
                if (pts < 0 || pts <= rec.lastAudioPts) continue;
                rec.mux->writeAudio(a.adts.data(), a.adts.size(), pts);
                rec.lastAudioPts = pts;
            }
        }
        masterDb = masterPeak > 0 ? std::max(20.f * std::log10(masterPeak), masterDb - 1.2f) : std::max(-90.f, masterDb - 1.2f);

        mark(5);
        gStage = 6;
        // --- interface
        using namespace ui_colors;
        const RECT pgmRect = pro ? kPPgm : kSPgm;
        const bool redraw = chromeDirty || gFrameNo % 3 == 0 || tr.active() || focus;
        chromeDirty = false;
        if (redraw) {
        ui.begin();
        ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
        auto card = [&](const RECT& r) {
            ui.fill(rf(r), ui_colors::card, 12);
            ui.frame(rf(r), line, 1.5f, 12);
        };
        auto button = [&](const RECT& r, const std::wstring& s, Color bg, Color fg, Font f = Font::Button, Color border = line) {
            ui.fill(rf(r), bg, 9);
            ui.frame(rf(r), border, 1.5f, 9);
            ui.text(s, rf(r), f, fg, Align::Center);
        };
        auto label = [&](const std::wstring& s, float x, float y, float w = 600, Color c = colors::dim) {
            ui.text(s, rf(x, y, x + w, y + 26), Font::Label, c);
        };
        auto field = [&](const RECT& r, const std::wstring& s, bool f, Font font = Font::Body) {
            ui.fill(rf(r), ui_colors::field, 8);
            ui.frame(rf(r), f ? blue : line, f ? 2.f : 1.5f, 8);
            ui.text(s + (f ? L"|" : L""), rf(float(r.left) + 14, float(r.top), float(r.right) - 10, float(r.bottom)), font, colors::text);
        };
        auto pill = [&](float x, float y, float w, float h, const std::wstring& s, Color bg, Color fg, Color border) {
            ui.fill(rf(x, y, x + w, y + h), bg, 7);
            ui.frame(rf(x, y, x + w, y + h), border, 1.5f, 7);
            ui.text(s, rf(x, y, x + w, y + h), Font::Mono, fg, Align::Center);
        };
        auto badge = [&](float x, float y, const wchar_t* s, Color bg) {
            const float w = ui.measure(s, Font::Mono) + 18;
            ui.fill(rf(x, y, x + w, y + 28), bg, 4);
            ui.text(s, rf(x, y, x + w, y + 28), Font::Mono, colors::text, Align::Center);
        };
        auto meterV = [&](float x, float top, float bottom, float db) {   // barre verticale -60..0 dBFS
            ui.fill(rf(x, top, x + 10, bottom), Color{0.03f, 0.035f, 0.04f}, 2);
            const float v = std::clamp((db + 60.f) / 60.f, 0.f, 1.f);
            if (v <= 0) return;
            const float y = bottom - (bottom - top) * v;
            ui.fill(rf(x, y, x + 10, bottom), db > -6 ? red : db > -18 ? amber : green, 2);
        };
        auto dbText = [](float db) { return db <= -59.f ? std::wstring(L"-∞") : fmt(L"%.1f", db); };

        // barre du haut
        const auto secsRec = rec.active() ? std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - rec.started).count() : 0;
        ui.fill(rf(kTop), Color{0.055f, 0.06f, 0.07f});
        ui.fill(rf(0, 59, W, 60), line);
        ui.text(L"ZU", rf(18, 0, 84, 60), Font::Large, colors::text);
        ui.text(L"▸", rf(70, 0, 92, 60), Font::Small, colors::dim);
        ui.text(cfg.project + (focus == 3 ? L"|" : L""), rf(kProject), Font::Normal, colors::text);
        ui.fill(rf(kModeBox), Color{0.04f, 0.045f, 0.055f}, 9);
        ui.frame(rf(kModeBox), line, 1.5f, 9);
        ui.fill(rf(kModeSimple), pro ? Color{0, 0, 0, 0} : blue, 7);
        ui.text(L"SIMPLE", rf(kModeSimple), Font::Label, pro ? colors::dim : colors::text, Align::Center);
        ui.fill(rf(kModePro), pro ? blue : Color{0, 0, 0, 0}, 7);
        ui.text(L"PRO", rf(kModePro), Font::Label, pro ? colors::text : colors::dim, Align::Center);
        if (std::chrono::steady_clock::now() < statusUntil)
            ui.text(status, rf(540, 0, pro ? 1020 : 1280, 60), Font::Small, amber, Align::Center);
        if (pro) {
            SYSTEMTIME st;
            GetLocalTime(&st);
            wchar_t clk[16];
            swprintf(clk, 16, L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
            ui.text(clk, rf(1030, 0, 1200, 60), Font::MonoBig, colors::text, Align::Center);
            if (rec.active()) pill(1212, 12, 210, 36, L"● REC " + hms(secsRec), redDeep, red, red);
            else pill(1212, 12, 210, 36, L"○ REC", btn, colors::dim, line);
            pill(1432, 12, 132, 36, L"HORS DIRECT", btn, colors::dim, line);
            ui.text(fmt(L"CPU %.0f %%", cpu) + L" · " + std::to_wstring(lateFrames) + L" img perdue" + (lateFrames > 1 ? L"s" : L""),
                    rf(1574, 0, 1906, 60), Font::Mono, colors::dim, Align::Right);
        } else {
            if (rec.active()) pill(1480, 12, 220, 38, L"● REC " + hms(secsRec), redDeep, red, red);
            pill(1712, 12, 190, 38, L"Hors antenne", btn, colors::text, line);
        }

        if (pro) {
            // --- scènes
            card(kPScenes);
            label(L"SCÈNES", 24, 80);
            for (size_t s = 0; s < cfg.scenes.size() && s < 13; ++s) {
                const RECT r = sceneRow(int(s));
                const int i = indexByName(cfg.scenes[s].source);
                const bool onAir = i >= 0 && i == pgm, onPvw = i >= 0 && i == pvw;
                if (onAir || onPvw) {
                    ui.fill(rf(r), onAir ? redDeep : greenDeep, 8);
                    ui.frame(rf(r), onAir ? red : green, 1.5f, 8);
                }
                ui.dot(float(r.left) + 18, float(r.top + r.bottom) / 2, 6, onAir ? red : onPvw ? green : Color{0.35f, 0.37f, 0.42f});
                ui.text(cfg.scenes[s].name, rf(float(r.left) + 36, float(r.top), float(r.right) - 70, float(r.bottom)), Font::Body,
                        i < 0 ? colors::dim : colors::text);
                if (s < 7) ui.text(L"F" + std::to_wstring(5 + s), rf(float(r.right) - 70, float(r.top), float(r.right) - 30, float(r.bottom)), Font::Mono, colors::dim, Align::Right);
                ui.text(L"✕", rf(float(r.right) - 28, float(r.top), float(r.right), float(r.bottom)), Font::Small, Color{0.4f, 0.42f, 0.47f}, Align::Center);
            }
            if (cfg.scenes.empty())
                ui.text(L"Une scène mémorise la source en PREVIEW et le titre.", rf(24, 120, 260, 170), Font::Small, colors::dim);
            button(kPAddScene, L"+ Scène", btn, colors::text);

            // --- PREVIEW / PROGRAM
            ui.text(L"PREVIEW", rf(282, 64, 400, 94), Font::Label, green);
            ui.text(n ? cams[size_t(pvw)].name : L"", rf(392, 64, 898, 94), Font::Body, colors::dim);
            ui.text(L"PROGRAM", rf(914, 64, 1040, 94), Font::Label, red);
            std::wstring pgmLabel = n ? cams[size_t(pgm)].name : L"";
            if (logoOn && hasLogo) pgmLabel += L" + logo";
            if (titleOn) pgmLabel += L" + titre";
            ui.text(pgmLabel, rf(1030, 64, 1530, 94), Font::Body, colors::dim);
            ui.fill(rf(kPPvw), colors::black);
            ui.frame(rf(grow(kPPvw, 2)), green, 2.5f, 6);
            ui.frame(rf(grow(kPPgm, 2)), red, 2.5f, 6);

            // --- transitions
            card(kPTransBar);
            button(kPCut, L"CUT", white, Color{0.05f, 0.05f, 0.06f}, Font::Large, white);
            button(kPAuto, L"AUTO", tr.autoRun ? red : blue, colors::text, Font::Large, tr.autoRun ? red : blue);
            ui.text(L"T-BAR", rf(536, 466, 600, 508), Font::Label, colors::dim);
            ui.fill(rf(kPTrack), Color{0.03f, 0.035f, 0.04f}, 5);
            const float hx = float(kPTrack.left) + (tr.active() ? tr.t : 0.f) * float(kPTrack.right - kPTrack.left);
            if (tr.active()) ui.fill(rf(float(kPTrack.left), float(kPTrack.top), hx, float(kPTrack.bottom)), red, 5);
            ui.fill(rf(hx - 10, 468, hx + 10, 506), tr.active() ? red : white, 4);
            ui.fill(rf(808, 466, 810, 508), line);
            for (int t = 0; t < kTransCount; ++t) {
                const bool sel = cfg.trans == t;
                button(transTypeRect(t), kTransNames[t], sel ? blueDeep : btn, t == kStinger ? colors::dim : colors::text, Font::Button, sel ? blue : line);
            }
            button(kPDur, fmt(L"%.1f s", cfg.autoMs / 1000.0), ui_colors::field, colors::text, Font::Mono);
            button(kPFtb, L"FTB", ftb ? colors::text : btn, ftb ? colors::black : colors::text, Font::Button, ftb ? colors::text : line);

            // --- multiview
            card(kPMulti);
            label(L"MULTIVIEW · CLIQUER = PREVIEW · DOUBLE-CLIC = CUT", 296, 542, 1000);
            button(kPAddSource, L"+ Source", btn, colors::text);
            for (int i = 0; i < shown; ++i) {
                const RECT& r = tiles[size_t(i)];
                const auto& c = cams[size_t(i)];
                ui.fill(rf(r), colors::black, 4);
                if (i == pgm) ui.frame(rf(grow(r, 2)), red, 3, 5);
                else if (i == pvw) ui.frame(rf(grow(r, 2)), green, 3, 5);
                std::wstring left, right;
                Color lc = colors::dim;
                if (c.media) {
                    left = c.video ? mmss(c.video->positionS()) + L" / " + mmss(c.video->durationS()) : L"Image";
                } else {
                    const bool connected = c.main ? c.main->isConnected() : (c.proxy && c.proxy->isConnected());
                    if (!connected) { left = L"Reconnexion…"; lc = amber; }
                    else {
                        left = c.stats.decodeFps < 25 ? fmt(L"%.0f i/s", c.stats.decodeFps) : fmt(L"%.1f Mb/s", c.stats.inputMbps);
                        if (c.rttMs >= 0) right = fmt(L"%.0f ms", c.rttMs);
                        if (c.stats.decodeFps < 25 || c.rttMs > 150) lc = amber;
                    }
                }
                ui.text(left, rf(float(r.left), float(r.bottom) + 4, float(r.right) - (right.empty() ? 0 : 64), float(r.bottom) + 30), Font::Mono, lc);
                ui.text(right, rf(float(r.right) - 60, float(r.bottom) + 4, float(r.right), float(r.bottom) + 30), Font::Mono, lc, Align::Right);
            }
            if (!n) ui.text(L"En attente des caméras : sur chaque téléphone, ouvrir Zu Camera puis DÉMARRER.  ·  « + Source » ou glisser des fichiers pour ajouter des médias.",
                            rf(296, 600, 1518, 640), Font::Body, colors::dim, Align::Center);

            // --- panneau de droite
            card(kPRight);
            static const wchar_t* tabs[4] = {L"Couches", L"Titres", L"Médias", L"Replay"};
            for (int t = 0; t < 4; ++t) {
                const RECT r = tabRect(t);
                ui.text(tabs[t], rf(r), Font::Button, t == tab ? colors::text : colors::dim, Align::Center);
                if (t == tab) ui.fill(rf(float(r.left), float(r.bottom) - 3, float(r.right), float(r.bottom)), blue, 1);
            }
            ui.fill(rf(1550, 116, 1902, 117), line);
            if (tab == 0) {
                label(L"SCÈNE PGM · COUCHES (HAUT → BAS)", 1556, 124, 340);
                auto layerRow = [&](const RECT& r, const std::wstring& s, const std::wstring& tag, bool on, bool sel) {
                    ui.fill(rf(r), sel ? blueDeep : Color{0.11f, 0.12f, 0.14f}, 8);
                    if (sel) ui.frame(rf(r), blue, 1.5f, 8);
                    ui.text(L"⠿", rf(float(r.left) + 8, float(r.top), float(r.left) + 30, float(r.bottom)), Font::Small, colors::dim);
                    ui.text(s, rf(float(r.left) + 34, float(r.top), float(r.right) - 90, float(r.bottom)), Font::Body, on ? colors::text : colors::dim);
                    ui.text(tag, rf(float(r.right) - 100, float(r.top), float(r.right) - 12, float(r.bottom)), Font::Label, on ? blue : colors::dim, Align::Right);
                };
                layerRow(kCLogoRow, logo.texture ? L"Logo (image)" : L"Logo " + cfg.logoText, logoOn ? L"GLOBAL ●" : L"masqué", logoOn, false);
                layerRow(kCTitleRow, L"Lower third — " + cfg.titleName, titleOn ? L"ANTENNE" : L"prêt", titleOn, true);
                layerRow(kCSrcRow, (n ? cams[size_t(pgm)].name : std::wstring(L"—")) + L" · plein cadre", L"", true, false);
                label(L"PROPRIÉTÉS · LOWER THIRD", 1556, 312, 340);
                ui.text(L"Nom", rf(1556, 340, 1896, 368), Font::Small, colors::dim);
                field(kCName, cfg.titleName, focus == 1);
                ui.text(L"Fonction", rf(1556, 416, 1896, 444), Font::Small, colors::dim);
                field(kCRole, cfg.titleRole, focus == 2);
                button(kCAnim, titleOn ? L"Retirer" : L"Animer entrée", titleOn ? redDeep : btn, colors::text, Font::Button, titleOn ? red : line);
                button(kCHold, cfg.holdS ? L"Durée " + std::to_wstring(cfg.holdS) + L" s" : L"Durée ∞", btn, colors::text);
                label(L"LOGO", 1556, 590, 340);
                if (!logo.texture) field(kCLogoText, cfg.logoText, focus == 4);
                else ui.text(L"Image : " + cfg.logoPath.substr(cfg.logoPath.find_last_of(L"\\/") + 1), rf(kCLogoText), Font::Small, colors::dim);
                button(kCLogoPick, logo.texture ? L"Changer l'image du logo…" : L"Utiliser une image (PNG)…", btn, colors::text);
            } else if (tab == 1) {
                label(L"DONNÉES RAPIDES — MÊME DESIGN, TEXTE DIFFÉRENT", 1556, 124, 340);
                const size_t m = std::min<size_t>(cfg.titles.size(), 7);
                for (size_t i = 0; i < m; ++i) {
                    const auto& t = cfg.titles[i];
                    const bool live = titleOn && t.name == cfg.titleName && t.role == cfg.titleRole;
                    field(qtName(int(i)), t.name, focus == 10 + int(i) * 2);
                    field(qtRole(int(i)), t.role, focus == 11 + int(i) * 2, Font::Small);
                    button(qtGo(int(i)), L"Antenne", live ? redDeep : btn, live ? red : colors::text, Font::Button, live ? red : line);
                }
                if (m < 7) button(RECT{1556, 154 + int(m) * 96, 1896, 194 + int(m) * 96}, L"+ Ligne", btn, colors::dim);
            } else if (tab == 2) {
                button(kMImport, L"Importer des fichiers", btn, colors::text);
                int row = 0;
                for (int i = 0; i < n && row < 12; ++i) {
                    const auto& c = cams[size_t(i)];
                    if (!c.media) continue;
                    const RECT r = mediaRow(row++);
                    const bool live = i == pgm, prev = i == pvw;
                    ui.fill(rf(r), live ? redDeep : prev ? greenDeep : Color{0.11f, 0.12f, 0.14f}, 8);
                    if (live || prev) ui.frame(rf(r), live ? red : green, 1.5f, 8);
                    ui.text(c.name, rf(float(r.left) + 14, float(r.top), float(r.right) - 100, float(r.bottom)), Font::Body, colors::text);
                    ui.text(c.video ? mmss(c.video->durationS()) : L"image", rf(float(r.right) - 100, float(r.top), float(r.right) - 12, float(r.bottom)),
                            Font::Mono, colors::dim, Align::Right);
                }
                if (!row) ui.text(L"Aucun média. Importer, ou glisser des vidéos et des images sur la fenêtre.", rf(1556, 190, 1900, 230), Font::Small, colors::dim);
                ui.text(L"Clic : PREVIEW · double-clic : CUT", rf(1556, 840, 1896, 868), Font::Small, colors::dim);
            } else {
                label(L"INSTANT REPLAY", 1556, 124, 340);
                ui.text(L"Tampon de 30 s par caméra, -5 / -10 / -15 / -30 s, ralenti.", rf(1556, 160, 1900, 190), Font::Small, colors::dim);
                ui.text(L"Prochaine version.", rf(1556, 192, 1900, 222), Font::Small, amber);
            }

            // --- audio
            card(kPAudio);
            label(L"AUDIO", 22, 898);
            button(kAfv, cfg.afv ? L"AFV ●" : L"AFV ○", cfg.afv ? blueDeep : btn, colors::text, Font::Button, cfg.afv ? blue : line);
            button(kPfl, soloIdx >= 0 ? L"PFL " + cams[size_t(soloIdx)].name : L"PFL casque", soloIdx >= 0 ? greenDeep : btn,
                   colors::text, Font::Small, soloIdx >= 0 ? green : line);
            int strip = 0;
            for (int i = 0; i < n && strip < 13; ++i) {
                const auto& c = cams[size_t(i)];
                if (!c.main) continue;
                const RECT r = stripRect(strip++);
                const bool src = i == audioIdx, muted = mutedSrc[c.name];
                ui.fill(rf(r), src ? Color{0.10f, 0.12f, 0.17f} : Color{0.07f, 0.075f, 0.09f}, 8);
                ui.frame(rf(r), src ? blue : line, 1.5f, 8);
                ui.text(c.name, rf(float(r.left) + 8, float(r.top) + 2, float(r.right) - 4, float(r.top) + 26), Font::Label, colors::text);
                const float db = c.media ? -90.f : levels[c.id];
                meterV(float(r.left) + 10, float(r.top) + 30, float(r.bottom) - 6, muted ? -90.f : db);
                ui.text(c.media ? L"muet" : dbText(db), rf(float(r.left) + 26, float(r.top) + 30, float(r.right) - 6, float(r.top) + 56), Font::Mono, colors::dim, Align::Right);
                const RECT mb{r.left + 26, r.bottom - 32, r.left + 58, r.bottom - 4}, sb{r.left + 64, r.bottom - 32, r.left + 96, r.bottom - 4};
                button(mb, L"M", muted ? white : btn, muted ? colors::black : colors::text, Font::Label);
                button(sb, L"S", soloIdx == i ? blue : btn, colors::text, Font::Label, soloIdx == i ? blue : line);
            }
            ui.fill(rf(kMaster), Color{0.10f, 0.12f, 0.17f}, 8);
            ui.frame(rf(kMaster), line, 1.5f, 8);
            ui.text(L"MASTER", rf(float(kMaster.left) + 8, float(kMaster.top) + 2, float(kMaster.right), float(kMaster.top) + 26), Font::Label, colors::text);
            meterV(float(kMaster.left) + 10, float(kMaster.top) + 30, float(kMaster.bottom) - 6, masterDb);
            meterV(float(kMaster.left) + 24, float(kMaster.top) + 30, float(kMaster.bottom) - 6, masterDb);
            ui.text(dbText(masterDb), rf(float(kMaster.left) + 36, float(kMaster.top) + 30, float(kMaster.right) - 6, float(kMaster.top) + 56), Font::Mono, colors::dim, Align::Right);
            const RECT mm{kMaster.left + 48, kMaster.bottom - 32, kMaster.right - 8, kMaster.bottom - 4};
            button(mm, monitor.muted ? L"écoute ✕" : L"écoute", monitor.muted ? white : btn, monitor.muted ? colors::black : colors::text, Font::Small);
            ui.text(cfg.afv ? L"Le son suit la source à l'antenne (AFV)." : L"Son fixe : " + cfg.audioFixed + L" (clic sur une tranche pour changer)",
                    rf(1180, 898, 1780, 924), Font::Small, colors::dim, Align::Right);

            // --- macros et intercom
            card(kPMacros);
            label(L"MACROS", 22, 1030, 90);
            static const wchar_t* macros[3] = {L"INTRODUCTION  F1", L"PAUSE  F2", L"FIN  F12"};
            for (int m = 0; m < 3; ++m) button(kMacro[m], macros[m], btn, colors::text);
            label(L"INTERCOM", 1080, 1030, 110);
            button(RECT{1190, 1022, 1470, 1064}, L"Parler à TOUS (maintenir)", Color{0.07f, 0.12f, 0.08f}, colors::dim, Font::Button, Color{0.15f, 0.3f, 0.18f});
            ui.text(L"Enregistrements : " + outDirShort, rf(1490, 1014, 1900, 1072), Font::Small, colors::dim, Align::Right);
        } else {
            // --- SIMPLE
            ui.text(L"À L'ANTENNE", rf(24, 68, 180, 100), Font::Label, red);
            ui.text(n ? cams[size_t(pgm)].name : L"—", rf(150, 68, 900, 100), Font::Body, colors::text);
            ui.frame(rf(grow(kSPgm, 2)), red, 2.5f, 6);
            ui.text(L"Touchez une source pour la passer à l'antenne avec un fondu de 0,5 s.", rf(24, 806, 1264, 834), Font::Body, colors::dim);
            for (int i = 0; i < shown; ++i) {
                ui.fill(rf(tiles[size_t(i)]), colors::black, 6);
                if (i == pgm) ui.frame(rf(grow(tiles[size_t(i)], 2)), red, 3, 7);
            }
            ui.fill(rf(addTile), Color{0.06f, 0.065f, 0.08f}, 8);
            ui.frame(rf(addTile), line, 1.5f, 8);
            ui.text(L"+", rf(float(addTile.left), float(addTile.top) + 10, float(addTile.right), float(addTile.top) + 60), Font::Large, colors::dim, Align::Center);
            ui.text(L"Ajouter un média", rf(float(addTile.left), float(addTile.top) + 60, float(addTile.right), float(addTile.bottom) - 8), Font::Body, colors::dim, Align::Center);

            card(RECT{1288, 104, 1900, 504});
            label(L"HABILLAGE", 1310, 116);
            auto toggleRow = [&](const RECT& r, const std::wstring& s, bool on) {
                ui.fill(rf(r), on ? blueDeep : btn, 10);
                ui.frame(rf(r), on ? blue : line, 1.5f, 10);
                ui.text(s, rf(float(r.left) + 24, float(r.top), float(r.right), float(r.bottom)), Font::Normal, colors::text);
                ui.text(on ? L"AFFICHÉ" : L"MASQUÉ", rf(float(r.left), float(r.top), float(r.right) - 24, float(r.bottom)), Font::Mono, on ? colors::text : colors::dim, Align::Right);
            };
            toggleRow(kSLogo, L"Logo", logoOn && hasLogo);
            toggleRow(kSTitle, L"Titre", titleOn);
            ui.text(L"Texte du titre", rf(1310, 288, 1878, 316), Font::Small, colors::dim);
            field(kSName, cfg.titleName, focus == 1, Font::Normal);
            ui.text(L"Fonction", rf(1310, 368, 1878, 396), Font::Small, colors::dim);
            field(kSRole, cfg.titleRole, focus == 2);
            ui.text(logo.texture ? L"Changer l'image du logo…" : L"Logo : utiliser une image (PNG)…", rf(kSLogoPick), Font::Small, blue);

            card(RECT{1288, 520, 1900, 730});
            label(L"SON", 1310, 532);
            ui.text(L"Source du son", rf(1310, 554, 1878, 582), Font::Small, colors::dim);
            ui.fill(rf(kSAudioSrc), ui_colors::field, 8);
            ui.frame(rf(kSAudioSrc), line, 1.5f, 8);
            ui.text(cfg.afv ? L"Suit la source à l'antenne" : cfg.audioFixed + L" (fixe)", rf(1326, 584, 1840, 632), Font::Body, colors::text);
            ui.text(L"⌄", rf(1840, 584, 1870, 626), Font::Normal, colors::text, Align::Center);
            ui.text(L"Niveau", rf(1310, 650, 1400, 690), Font::Small, colors::dim);
            ui.fill(rf(1410, 664, 1760, 676), Color{0.03f, 0.035f, 0.04f}, 6);
            const float v = std::clamp((masterDb + 60.f) / 60.f, 0.f, 1.f);
            if (v > 0) ui.fill(rf(1410, 664, 1410 + 350 * v, 676), masterDb > -6 ? red : masterDb > -18 ? amber : green, 6);
            ui.text(dbText(masterDb) + L" dB", rf(1760, 650, 1878, 690), Font::Mono, colors::text, Align::Right);
            ui.text(monitor.muted ? L"écoute coupée" : widen(monitor.status()), rf(1310, 688, 1878, 716), Font::Small, colors::dim);

            if (rec.active()) {
                ui.fill(rf(kSRec), redDeep, 14);
                ui.frame(rf(kSRec), red, 3, 14);
                ui.dot(float(kSRec.left) + 48, float(kSRec.top + kSRec.bottom) / 2, 12, colors::text);
                ui.text(L"ARRÊTER L'ENREGISTREMENT", rf(float(kSRec.left) + 70, float(kSRec.top), float(kSRec.right), float(kSRec.bottom)), Font::Large, colors::text, Align::Center);
            } else {
                ui.fill(rf(kSRec), btn, 14);
                ui.frame(rf(kSRec), line, 2, 14);
                ui.dot(float(kSRec.left) + 48, float(kSRec.top + kSRec.bottom) / 2, 12, red);
                ui.text(L"ENREGISTRER", rf(float(kSRec.left) + 70, float(kSRec.top), float(kSRec.right), float(kSRec.bottom)), Font::Large, colors::text, Align::Center);
            }
            ui.fill(rf(kSLive), btn, 14);
            ui.frame(rf(kSLive), line, 2, 14);
            ui.text(L"DIFFUSER EN DIRECT", rf(kSLive), Font::Large, colors::text, Align::Center);
            ui.text(L"YouTube · Facebook · Serveur privé — configurés dans le projet", rf(1288, 1040, 1900, 1072), Font::Small, colors::dim, Align::Center);
        }
        ui.end();
        }
        if (redraw) { mark(6); ++chromeCount; }
        gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
        quad.draw(comp.program(), uiTex.Get(), pgmRect, 1.f);

        // images des sources (processeur vidéo), puis étiquettes par-dessus
        for (int i = 0; i < shown; ++i)
            if (tileFrames[size_t(i)]) comp.blit(*tileFrames[size_t(i)], uiTex.Get(), tiles[size_t(i)]);
        if (pro && n && pgmFrames[size_t(pvw)]) comp.blit(*pgmFrames[size_t(pvw)], uiTex.Get(), kPPvw);
        over.begin();
        if (!n) over.text(L"En attente d'une image…", rf(pgmRect), Font::Large, colors::dim, Align::Center);
        auto obadge = [&](float x, float y, const wchar_t* s, Color bg) {
            const float w = over.measure(s, Font::Mono) + 18;
            over.fill(rf(x, y, x + w, y + 28), bg, 4);
            over.text(s, rf(x, y, x + w, y + 28), Font::Mono, colors::text, Align::Center);
        };
        for (int i = 0; i < shown; ++i) {
            const RECT& r = tiles[size_t(i)];
            const auto& c = cams[size_t(i)];
            over.fill(rf(float(r.left), float(r.bottom) - 30, float(r.right), float(r.bottom)), Color{0, 0, 0, 0.55f});
            over.text((pro ? L"" : std::to_wstring(i + 1) + L"  ") + c.name, rf(float(r.left) + 10, float(r.bottom) - 30, float(r.right) - 6, float(r.bottom)), Font::Label, colors::text);
            if (i == pgm) obadge(float(r.left), float(r.top), L"PGM", red);
            else if (pro && i == pvw) obadge(float(r.left), float(r.top), L"PVW", green);
            if (c.media) {
                const D2D1_RECT_F x = rf(float(r.right) - 32, float(r.top) + 2, float(r.right) - 2, float(r.top) + 32);
                over.fill(x, Color{0, 0, 0, 0.6f}, 6);
                over.text(L"✕", x, Font::Small, colors::text, Align::Center);
            }
        }
        if (pro) {
            obadge(float(kPPvw.left), float(kPPvw.top), L"PVW", green);
            obadge(float(kPPgm.left), float(kPPgm.top), L"PGM", red);
        } else {
            obadge(float(kSPgm.left), float(kSPgm.top), L"PGM", red);
        }
        over.end();

        { const auto t = std::chrono::steady_clock::now(); stageMs[8] += std::chrono::duration<double, std::milli>(t - stageT).count(); stageT = t; }
        gStage = 7;
        {
            ComPtr<ID3D11Texture2D> back;
            swap->GetBuffer(0, IID_PPV_ARGS(&back));
            gpu.ctx->CopyResource(back.Get(), uiTex.Get());
            swap->Present(1, 0);
        }

        if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
        mark(7);
        gStage = 8;
        // --- chaque seconde : statistiques, tally répété (une caméra qui se reconnecte retrouve son état)
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextStats) {
            nextStats = now + std::chrono::seconds(1);
            cpu = cpuPercent();
            if (++stageFrames % 5 == 0) {
                std::printf("[profil] ms/image : program %.1f · audio %.1f · décor %.1f ms × %d · vidéos+étiquettes %.1f · affichage %.1f · retards %lld\n",
                            stageMs[4] / 150, stageMs[5] / 150, chromeCount ? stageMs[6] / chromeCount : 0.0, chromeCount, stageMs[8] / 150, stageMs[7] / 150, static_cast<long long>(lateFrames));
                chromeCount = 0;
                std::fill(std::begin(stageMs), std::end(stageMs), 0.0);
            }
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
