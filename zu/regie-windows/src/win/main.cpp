// Zu Régie v0.2 — régie Windows, modes Simple et Pro.
//
// Réception SRT des caméras Zu Camera + médias (vidéos, images) -> décodage GPU -> PROGRAM
// (coupe, fondu, AUTO, T-BAR) + logo et titre incrustés -> enregistrement H.264 matériel avec l'audio.
// Interfaces : maquettes « Zu Desktop — Windows » 02 (Régie PRO) et 03 (Régie SIMPLE).
// Aucune image vidéo ne passe par la mémoire CPU (invariant I-7).

#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <wincrypt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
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
#include "live.h"
#include "mixer.h"
#include "qr.h"
#include "intercom.h"
#include "output.h"
#include "remote.h"
#include "sources.h"
#include "replay.h"
#include "ui.h"

#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <timeapi.h>
#include <mmsystem.h>
#include <dxgi1_4.h>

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

// ---------------------------------------------------------------- réglages de la machine (maquette 13, %LOCALAPPDATA%\Zu\reglages.txt)

constexpr int kPermRows = 10, kRoleCount = 4;
const wchar_t* const kPermNames[kPermRows] = {L"Voir PROGRAM / Multiview", L"Changer de caméra, CUT / AUTO", L"Titres, logos, couches", L"Lancer des médias",
                                              L"Audio (mute, volumes)", L"Démarrer / arrêter REC", L"Démarrer / arrêter le direct",
                                              L"Piloter les caméras distantes", L"Intercom : parler", L"Gérer appareils et réglages"};
const wchar_t* const kRoleNames[kRoleCount] = {L"Réalisateur", L"Assistant", L"Cadreur", L"Observateur"};

struct Prefs {
    std::string file;
    // 2 : oui, 1 : limité, 0 : non
    int perm[kPermRows][kRoleCount] = {{2, 2, 1, 2}, {2, 2, 0, 0}, {2, 2, 0, 0}, {2, 2, 0, 0}, {2, 1, 0, 0},
                                       {2, 0, 0, 0}, {2, 0, 0, 0}, {2, 1, 0, 0}, {2, 2, 2, 0}, {2, 0, 0, 0}};
    bool codeRequired = false;   // un appareil inconnu sans le bon code est refusé
    bool manualAccept = true;    // sinon : un appareil inconnu est accepté d'office
    int latencyMs = 120;
    int bitrateK = 8000;
    std::string outDir;
    void load() {
        std::ifstream in(widen(file).c_str());
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "permission" && v.size() >= 6) {
                const int r = std::atoi(v.c_str());
                const auto bar = v.find('|');
                if (r >= 0 && r < kPermRows && bar != std::string::npos)
                    for (int c = 0; c < kRoleCount && bar + 1 + size_t(c) < v.size(); ++c) perm[r][c] = std::clamp(v[bar + 1 + size_t(c)] - '0', 0, 2);
            } else if (k == "code_obligatoire") codeRequired = v == "1";
            else if (k == "acceptation_manuelle") manualAccept = v != "0";
            else if (k == "latence_srt") latencyMs = std::clamp(std::atoi(v.c_str()), 40, 2000);
            else if (k == "debit_kbps") bitrateK = std::clamp(std::atoi(v.c_str()), 2000, 50000);
            else if (k == "dossier") outDir = v;
        }
    }
    void save() const {
        std::ofstream f(widen(file).c_str(), std::ios::trunc);
        f << "# Zu Régie : réglages de cette machine (écran Réglages)\n";
        for (int r = 0; r < kPermRows; ++r) {
            f << "permission=" << r << '|';
            for (int c = 0; c < kRoleCount; ++c) f << perm[r][c];
            f << '\n';
        }
        f << "code_obligatoire=" << (codeRequired ? 1 : 0) << "\nacceptation_manuelle=" << (manualAccept ? 1 : 0) << "\nlatence_srt=" << latencyMs
          << "\ndebit_kbps=" << bitrateK << "\ndossier=" << outDir << "\n";
    }
};

// Lance une commande sans fenêtre et renvoie ce qu'elle écrit (diagnostic : pare-feu).
std::string runHidden(std::wstring cmd) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::string out;
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(wr);
        wr = nullptr;
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) out.append(buf, n);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (wr) CloseHandle(wr);
    CloseHandle(rd);
    return out;
}

// ---------------------------------------------------------------- réglages mémorisés (%LOCALAPPDATA%\Zu\regie.txt)

struct QuickTitle { std::wstring name, role; };
// Macro (maquette 12) : suite d'actions. Types : 0 CUT, 1 AUTO, 2 MÉDIA, 3 AUDIO, 4 LOGO, 5 TITRE, 6 REC, 7 DIRECT, 8 ATTENTE, 9 NOIR
struct MacroStep { int type = 1; std::wstring arg; float val = 1, dur = 0; };
struct MacroDef { std::wstring name; int key = 0; std::vector<MacroStep> steps; };   // key : 1-4 ou 12 (touche F), 0 aucune
struct Scene { std::wstring name, source; bool title = false; };   // un plan nommé : une source (+ titre)
// Scène composée (maquette 04) : couches de sources posées sur un fond, rendue comme une source à part entière.
struct CompoLayer {
    std::wstring src;                       // nom de la source (caméra ou média)
    int x = 0, y = 0, w = 1920, h = 1080;   // position dans l'image 1920×1080
    int ct = 0, cb = 0, cl = 0, cr = 0;     // rognage haut, bas, gauche, droite (pixels de la source ramenée à 1920×1080)
    int op = 100;                           // opacité %
    bool vis = true;
};
struct Compo { std::wstring name; int bg = 1; std::vector<CompoLayer> layers; };   // couches : du fond vers l'avant
constexpr int kCompoBgCount = 5;
const wchar_t* const kCompoBgNames[kCompoBgCount] = {L"Noir", L"Bleu nuit", L"Gris", L"Blanc", L"Vert (incrustation)"};
const float kCompoBg[kCompoBgCount][3] = {{0, 0, 0}, {0.04f, 0.07f, 0.16f}, {0.2f, 0.21f, 0.24f}, {1, 1, 1}, {0, 0.7f, 0.25f}};

enum Trans { kCut, kFade, kWipe, kSlide, kZoom, kStinger, kTransCount };
const wchar_t* const kTransNames[kTransCount] = {L"CUT", L"FADE", L"WIPE", L"SLIDE", L"ZOOM", L"STINGER"};

// Clé de diffusion : chiffrée pour ce compte Windows (DPAPI) avant d'être écrite dans le fichier du projet.
std::string protectKey(const std::string& plain) {
    if (plain.empty()) return {};
    DATA_BLOB in{DWORD(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))}, out{};
    if (!CryptProtectData(&in, L"Zu", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::string hex;
    char b[3];
    for (DWORD i = 0; i < out.cbData; ++i) { std::snprintf(b, 3, "%02X", out.pbData[i]); hex += b; }
    LocalFree(out.pbData);
    return hex;
}
std::string unprotectKey(const std::string& hex) {
    if (hex.size() < 2) return {};
    std::vector<BYTE> raw;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) raw.push_back(BYTE(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
    DATA_BLOB in{DWORD(raw.size()), raw.data()}, out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::string s(reinterpret_cast<char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return s;
}

// Destination de diffusion du projet (maquette 08)
struct Dest {
    std::wstring name;   // « YouTube »
    std::string url;     // rtmp(s)://… ou srt://…
    std::string key;     // clé de diffusion (en clair en mémoire seulement) ou streamid SRT
    bool on = true;
};

struct Settings {
    bool pro = false;
    std::wstring project = L"Ma production";
    std::wstring titleName = L"Nom de l'intervenant", titleRole = L"Fonction";
    // style du titre (maquette 05) : modèle, couleur, tailles (px à l'antenne), opacité du fond, position, animation
    int tStyle = 0, tColor = 0, tNameSz = 72, tRoleSz = 46, tBg = 88, tPos = 0, tAnim = 0, tCount = 300;
    std::wstring logoPath, logoText = L"GLIS VISION";
    int autoMs = 800, trans = kFade, holdS = 0;
    bool afv = true;                 // le son suit la source à l'antenne ; sinon source fixe (console)
    std::wstring audioFixed;         // nom de la source fixe
    std::vector<QuickTitle> titles;
    std::vector<MacroDef> macros;
    std::vector<Scene> scenes;
    std::vector<Dest> dests;         // diffusion en direct
    std::vector<Compo> compos;       // scènes composées (maquette 04)
    bool iso = true;                 // enregistrer aussi chaque caméra telle quelle (ISO)
    std::vector<std::string> mixLines;   // mélangeur audio (voir AudioMixer::save)
    std::vector<std::wstring> media;   // fichiers médias du projet
    std::vector<std::wstring> playlist;   // maquette 10
    bool plAuto = true, plLoop = false;
    std::wstring plEnd;              // fin de playlist : vide = rester sur le dernier, sinon nom de la source
    std::wstring opened;             // dernière ouverture "AAAA-MM-JJ HH:MM"
    int maxCams = 0;                 // caméras vues dans ce projet
    bool logoOnStart = false;        // logo affiché dès l'ouverture (« logo permanent »)
    std::string path;

    void defaultMacros() {
        macros = {
            {L"INTRODUCTION", 1, {{9, L"", 0, 0}, {3, L"", 0, 2}, {4, L"", 1, 0}, {6, L"", 1, 0}, {1, L"", 1, 0}}},
            {L"PAUSE", 2, {{5, L"", 0, 0}, {9, L"", 1, 0}}},
            {L"FIN", 12, {{5, L"", 0, 0}, {3, L"", -60, 3}, {9, L"", 1, 0}, {8, L"", 3, 0}, {6, L"", 0, 0}}},
        };
    }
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
            else if (k == "titre_style") tStyle = std::clamp(_wtoi(v.c_str()), 0, 5);
            else if (k == "titre_couleur") tColor = std::clamp(_wtoi(v.c_str()), 0, 4);
            else if (k == "titre_taille_nom") tNameSz = std::clamp(_wtoi(v.c_str()), 24, 160);
            else if (k == "titre_taille_fonction") tRoleSz = std::clamp(_wtoi(v.c_str()), 16, 120);
            else if (k == "titre_fond") tBg = std::clamp(_wtoi(v.c_str()), 0, 100);
            else if (k == "titre_position") tPos = std::clamp(_wtoi(v.c_str()), 0, 2);
            else if (k == "titre_animation") tAnim = std::clamp(_wtoi(v.c_str()), 0, 2);
            else if (k == "titre_rebours") tCount = std::clamp(_wtoi(v.c_str()), 10, 36000);
            else if (k == "logo") logoPath = v;
            else if (k == "logo_texte") logoText = v;
            else if (k == "auto_ms") autoMs = std::clamp(_wtoi(v.c_str()), 200, 5000);
            else if (k == "transition") trans = std::clamp(_wtoi(v.c_str()), 0, int(kTransCount) - 1);
            else if (k == "titre_duree") holdS = std::clamp(_wtoi(v.c_str()), 0, 600);
            else if (k == "son") afv = v != L"fixe";
            else if (k == "son_source") audioFixed = v;
            else if (k == "ouvert") opened = v;
            else if (k == "cameras") maxCams = _wtoi(v.c_str());
            else if (k == "logo_actif") logoOnStart = v == L"1";
            else if (k == "iso") iso = v == L"1";
            else if (k == "media") media.push_back(v);
            else if (k == "compo") { auto s = split(v); compos.push_back({s[0], s.size() > 1 ? std::clamp(_wtoi(s[1].c_str()), 0, kCompoBgCount - 1) : 1, {}}); }
            else if (k == "couche" && !compos.empty()) {
                auto s = split(v);
                CompoLayer l;
                l.src = s[0];
                int* fs[] = {&l.x, &l.y, &l.w, &l.h, &l.ct, &l.cb, &l.cl, &l.cr, &l.op};
                for (size_t q = 0; q < 9 && q + 1 < s.size(); ++q) *fs[q] = _wtoi(s[q + 1].c_str());
                l.vis = s.size() < 11 || s[10] != L"0";
                compos.back().layers.push_back(l);
            }
            else if (k == "playlist") playlist.push_back(v);
            else if (k == "pl_auto") plAuto = v == L"1";
            else if (k == "pl_boucle") plLoop = v == L"1";
            else if (k == "pl_fin") plEnd = v;
            else if (k == "voie" || k == "mix_pgm" || k == "mix_casque" || k == "mix_mode") mixLines.push_back(line);
            else if (k == "destination") {
                std::vector<std::wstring> p;
                std::wstringstream ss(v);
                for (std::wstring x; std::getline(ss, x, L'|');) p.push_back(x);
                p.resize(4);
                dests.push_back(Dest{p[0], narrow(p[1]), unprotectKey(narrow(p[2])), p[3] != L"0"});
            }
            else if (k == "titre") { auto s = split(v); titles.push_back({s[0], s.size() > 1 ? s[1] : L""}); }
            else if (k == "macro") { auto s = split(v); macros.push_back({s[0], s.size() > 1 ? _wtoi(s[1].c_str()) : 0, {}}); }
            else if (k == "etape" && !macros.empty()) {
                auto s = split(v);
                MacroStep st;
                st.type = std::clamp(_wtoi(s[0].c_str()), 0, 9);
                if (s.size() > 1) st.arg = s[1];
                if (s.size() > 2) st.val = float(_wtof(s[2].c_str()));
                if (s.size() > 3) st.dur = float(_wtof(s[3].c_str()));
                macros.back().steps.push_back(st);
            }
            else if (k == "scene") { auto s = split(v); scenes.push_back({s[0], s.size() > 1 ? s[1] : L"", s.size() > 2 && s[2] == L"1"}); }
        }
        if (trans == kStinger) trans = kFade;
        if (titles.empty()) titles.push_back({titleName, titleRole});
        if (macros.empty()) defaultMacros();
    }
    void save() const {
        std::ofstream f(widen(path).c_str());
        f << "mode=" << (pro ? "pro" : "simple") << "\n"
          << "projet=" << narrow(project) << "\n"
          << "titre_nom=" << narrow(titleName) << "\n"
          << "titre_fonction=" << narrow(titleRole) << "\n"
          << "titre_style=" << tStyle << "\ntitre_couleur=" << tColor << "\ntitre_taille_nom=" << tNameSz << "\ntitre_taille_fonction=" << tRoleSz
          << "\ntitre_fond=" << tBg << "\ntitre_position=" << tPos << "\ntitre_animation=" << tAnim << "\ntitre_rebours=" << tCount << "\n"
          << "logo=" << narrow(logoPath) << "\n"
          << "logo_texte=" << narrow(logoText) << "\n"
          << "auto_ms=" << autoMs << "\n"
          << "transition=" << trans << "\n"
          << "titre_duree=" << holdS << "\n"
          << "son=" << (afv ? "afv" : "fixe") << "\n"
          << "son_source=" << narrow(audioFixed) << "\n"
          << "ouvert=" << narrow(opened) << "\n"
          << "cameras=" << maxCams << "\n"
          << "logo_actif=" << (logoOnStart ? 1 : 0) << "\n"
          << "iso=" << (iso ? 1 : 0) << "\n";
        for (auto& l : mixLines) f << l << "\n";
        for (auto& m : media) f << "media=" << narrow(m) << "\n";
        for (auto& m : playlist) f << "playlist=" << narrow(m) << "\n";
        f << "pl_auto=" << (plAuto ? 1 : 0) << "\npl_boucle=" << (plLoop ? 1 : 0) << "\npl_fin=" << narrow(plEnd) << "\n";
        for (auto& d : dests) f << "destination=" << narrow(d.name) << "|" << d.url << "|" << protectKey(d.key) << "|" << (d.on ? 1 : 0) << "\n";
        for (auto& t : titles) f << "titre=" << narrow(t.name) << "|" << narrow(t.role) << "\n";
        for (auto& m : macros) {
            f << "macro=" << narrow(m.name) << "|" << m.key << "\n";
            for (auto& s : m.steps) f << "etape=" << s.type << "|" << narrow(s.arg) << "|" << s.val << "|" << s.dur << "\n";
        }
        for (auto& s : scenes) f << "scene=" << narrow(s.name) << "|" << narrow(s.source) << "|" << (s.title ? 1 : 0) << "\n";
        for (auto& c : compos) {
            f << "compo=" << narrow(c.name) << "|" << c.bg << "\n";
            for (auto& l : c.layers)
                f << "couche=" << narrow(l.src) << "|" << l.x << "|" << l.y << "|" << l.w << "|" << l.h << "|" << l.ct << "|" << l.cb << "|" << l.cl << "|"
                  << l.cr << "|" << l.op << "|" << (l.vis ? 1 : 0) << "\n";
        }
    }
};

// ---------------------------------------------------------------- sources (caméras et médias)

// Source d'une scène composée : l'image est rendue par la boucle principale et publiée ici.
class CompoSource : public Source {
public:
    CompoSource(GpuContext& g, std::string l) : Source(g, std::move(l)) { connected_ = true; keepReplay = false; }
    void stop() override {}
    void push(FramePtr f) { publish(std::move(f)); }
};

struct Camera {
    std::string id;           // "cam1@192.168.0.190" ou "média:<chemin>"
    std::string key;          // clé de l'appareil (appairage) ; "ip:<adresse>" pour une ancienne Zu Camera
    std::wstring model;       // « Galaxy A05 »
    std::wstring name;        // "CAM1", "INTRO.MP4"
    bool media = false;
    Source* main = nullptr;
    Source* proxy = nullptr;
    VideoFileSource* video = nullptr;   // médias vidéo : position de lecture
    bool replay = false;      // lecteur Instant Replay
    bool compo = false;       // scène composée (maquette 04)
    std::wstring path;        // médias : fichier
    SourceStats stats;        // flux principal, mis à jour chaque seconde
    SourceStats proxyStats;   // flux proxy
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

// ---------------------------------------------------------------- appairage des caméras (maquette 07)

// "#!::r=zu/cam1/main,m=publish,u=C4190E7B,n=Galaxy A05" -> sidField(…, "u") == "C4190E7B"
std::string sidField(const std::string& sid, const char* key) {
    std::string body = sid.rfind("#!::", 0) == 0 ? sid.substr(4) : sid;
    const std::string k = std::string(key) + "=";
    size_t p = 0;
    while (p <= body.size()) {
        const size_t e = std::min(body.find(',', p), body.size());
        if (body.compare(p, k.size(), k) == 0) return body.substr(p + k.size(), e - p - k.size());
        p = e + 1;
    }
    return {};
}
// "ZU STAT bat=80 rssi=-54" -> statField(…, "bat") == "80"
std::string statField(const std::string& st, const char* key) {
    const std::string k = std::string(" ") + key + "=";
    const auto p = st.find(k);
    if (p == std::string::npos) return {};
    const auto b = p + k.size();
    return st.substr(b, st.find(' ', b) == std::string::npos ? std::string::npos : st.find(' ', b) - b);
}
// "C4190E7B" -> « C4:19:0E:7B »
std::wstring prettyKey(const std::string& k) {
    if (k.rfind("ip:", 0) == 0) return L"aucune (ancienne Zu Camera)";
    std::wstring s;
    for (size_t i = 0; i < k.size(); ++i) { if (i && i % 2 == 0) s += L':'; s += wchar_t(k[i]); }
    return s;
}

// Appareil accepté par cette régie : il se reconnecte ensuite sans demande.
struct Device {
    std::string key;
    std::wstring model, label;          // label : nom dans la production (« BALCON »)
    int height = 0, fps = 0, kbps = 0;  // 0 : réglage choisi sur le téléphone
    int freezeMs = 500;                 // si perte à l'antenne : image gelée pendant…
    std::wstring fallback;              // …puis bascule vers cette caméra ("" : rester figé)
    int role = 2;                       // rôle (maquette 13) : 0 réalisateur, 1 assistant, 2 cadreur, 3 observateur
};

struct Pairing {
    std::mutex mu;
    std::string file;
    std::vector<Device> known;
    std::set<std::string> refused;      // refusés pendant cette session
    struct Pending {
        std::string key, ip, caps;
        std::wstring model, cam;
        std::vector<std::unique_ptr<Source>> srcs;
        std::chrono::steady_clock::time_point since;
    };
    std::vector<Pending> pending;
    std::vector<std::unique_ptr<Source>> parked;   // sources refusées : arrêtées, libérées à la fermeture
    // Refus en cours : la connexion reste ouverte quelques secondes pour que le téléphone lise « ZU REFUSE ».
    std::vector<std::pair<std::unique_ptr<Source>, std::chrono::steady_clock::time_point>> refusing;
    std::string code, prev;
    std::chrono::steady_clock::time_point codeAt;
    std::wstring notice;                // message pour la barre d'état (fil SRT -> fil d'affichage)
    bool codeRequired = false, manualAccept = true;   // règles d'admission (écran Réglages)
    std::map<std::string, std::wstring> seen;        // dernière connexion par clé (« 07:42 »)

    Device* find(const std::string& key) {
        for (auto& d : known) if (d.key == key) return &d;
        return nullptr;
    }
    void newCode() {
        static std::mt19937 rng{std::random_device{}()};
        prev = code;
        code = fmtA("%06u", unsigned(rng() % 1000000));
        codeAt = std::chrono::steady_clock::now();
    }
    static std::string fmtA(const char* f, unsigned v) { char b[16]; std::snprintf(b, sizeof b, f, v); return b; }
    void load() {
        std::ifstream in(widen(file).c_str());
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("appareil=", 0) != 0) continue;
            std::vector<std::string> p;
            std::stringstream ss(line.substr(9));
            for (std::string x; std::getline(ss, x, '|');) p.push_back(x);
            if (p.empty() || p[0].empty()) continue;
            p.resize(9);
            Device d;
            d.key = p[0];
            d.model = widen(p[1]);
            d.label = widen(p[2]);
            d.height = std::atoi(p[3].c_str());
            d.fps = std::atoi(p[4].c_str());
            d.kbps = std::atoi(p[5].c_str());
            d.freezeMs = p[6].empty() ? 500 : std::atoi(p[6].c_str());
            d.fallback = widen(p[7]);
            d.role = p[8].empty() ? 2 : std::clamp(std::atoi(p[8].c_str()), 0, 3);
            known.push_back(d);
        }
    }
    void save() {
        std::ofstream f(widen(file).c_str(), std::ios::trunc);
        f << "# Zu Régie : caméras acceptées (clé|modèle|nom|hauteur|i/s|kb/s|gel ms|bascule|rôle)\n";
        for (auto& d : known)
            f << "appareil=" << d.key << '|' << narrow(d.model) << '|' << narrow(d.label) << '|' << d.height << '|' << d.fps << '|' << d.kbps
              << '|' << d.freezeMs << '|' << narrow(d.fallback) << '|' << d.role << '\n';
    }
};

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
            c.key = sidField(s->streamId, "u");
            if (c.key.empty()) c.key = "ip:" + id.substr(id.find('@') + 1);
            c.model = widen(sidField(s->streamId, "n"));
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
        c.path = path;
        c.main = s.get();
        c.video = video;
        std::lock_guard<std::mutex> lk(mu);
        cams.push_back(c);
        owned.push_back(std::move(s));
    }

    void addCompo(std::unique_ptr<Source> s, const std::wstring& name) {
        Camera c;
        c.id = "compo:" + narrow(name);
        c.name = name;
        c.media = true;
        c.compo = true;
        c.main = s.get();
        std::lock_guard<std::mutex> lk(mu);
        cams.push_back(c);
        owned.push_back(std::move(s));
    }

    // Lecteur de replay : une source « REPLAY » ajoutée en fin de liste à la première utilisation.
    void addReplay(std::unique_ptr<Source> s) {
        Camera c;
        c.id = "replay";
        c.name = L"REPLAY";
        c.media = true;
        c.replay = true;
        c.main = s.get();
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

// Compression partagée (maquette 08) : un seul encodeur H.264 matériel pour l'enregistrement PROGRAM
// et toutes les destinations du direct. Il tourne tant que l'un des deux est actif.
struct Recorder {
    std::unique_ptr<MfH264Encoder> enc;
    std::unique_ptr<TsMuxer> mux;          // fichier PROGRAM, pendant l'enregistrement seulement
    std::mutex muxMu;                      // vidéo écrite par le fil de l'encodeur, audio par le fil principal
    std::vector<LiveDestination*> outs;    // destinations du direct alimentées (sous muxMu)
    int64_t audioOffset = 0;               // PTS caméra -> PTS de sortie, fixé au passage à l'antenne
    int audioCam = -1;
    int64_t lastAudioPts = -1;
    std::ofstream file;
    std::string path;
    int64_t frames = 0;
    bool recording = false;
    bool recWaitKey = false;               // encodeur déjà lancé (direct) : le fichier commence à la prochaine image clé
    std::chrono::steady_clock::time_point started;
    std::string encName;

    bool active() const { return recording; }     // enregistrement en cours
    bool encoding() const { return bool(enc); }   // compression en cours (enregistrement ou direct)

    bool ensureEncoder(GpuContext& gpu, const Options& o) {
        if (enc) return true;
        enc = std::make_unique<MfH264Encoder>();
        if (!enc->init(gpu, W, H, kFps, o.bitrate, o.encoder, [this](const uint8_t* au, size_t n, int64_t pts, bool key) {
                std::lock_guard<std::mutex> lk(muxMu);
                if (mux && (!recWaitKey || key)) { recWaitKey = false; mux->writeVideo(au, n, pts, key); }
                for (auto* d : outs) d->video(au, n, pts, key);
            })) {
            enc.reset();
            return false;
        }
        encName = enc->name();
        frames = 0;
        audioCam = -1;
        lastAudioPts = -1;
        std::printf("[sortie] compression démarrée (%s, %d kb/s)\n", encName.c_str(), o.bitrate / 1000);
        return true;
    }
    void stopEncoderIfIdle() {
        bool idle;
        {
            std::lock_guard<std::mutex> lk(muxMu);
            idle = !recording && outs.empty();
        }
        if (idle && enc) {
            enc->stop();
            enc.reset();
            std::printf("[sortie] compression arrêtée\n");
        }
    }

    // name : début du nom de fichier (« Culte-dimanche_20261221-093000 »)
    bool start(GpuContext& gpu, const Options& o, const std::string& dir, const std::string& name) {
        if (recording) return true;
        const bool already = bool(enc);
        if (!ensureEncoder(gpu, o)) return false;
        CreateDirectoryW(widen(dir).c_str(), nullptr);
        const std::string p = dir + "\\" + name + "_PGM.ts";
        std::lock_guard<std::mutex> lk(muxMu);
        file.open(widen(p), std::ios::binary);
        if (!file) { std::fprintf(stderr, "[rec] impossible de créer %s\n", p.c_str()); return false; }
        path = p;
        mux = std::make_unique<TsMuxer>([this](const uint8_t* d, size_t n) { file.write(reinterpret_cast<const char*>(d), std::streamsize(n)); }, true);
        recording = true;
        recWaitKey = already;
        started = std::chrono::steady_clock::now();
        std::printf("[rec] début -> %s\n", path.c_str());
        return true;
    }

    void stop() {
        if (!recording) return;
        {
            std::lock_guard<std::mutex> lk(muxMu);
            mux.reset();
            file.close();
            recording = false;
        }
        std::printf("[rec] fin -> %s\n", path.c_str());
        stopEncoderIfIdle();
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
    return CreateWindowExW(WS_EX_ACCEPTFILES, L"ZuRegie", L"Zu Régie v0.3.15", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
}

bool inside(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
D2D1_RECT_F rf(const RECT& r) { return D2D1::RectF(float(r.left), float(r.top), float(r.right), float(r.bottom)); }
D2D1_RECT_F rf(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }
RECT grow(const RECT& r, int d) { return RECT{r.left - d, r.top - d, r.right + d, r.bottom + d}; }

std::wstring wfmt(const wchar_t* f, ...) {   // printf large, plusieurs arguments
    wchar_t b[256];
    va_list ap;
    va_start(ap, f);
    vswprintf(b, 256, f, ap);
    va_end(ap);
    std::wstring s = b;
    std::replace(s.begin(), s.end(), L'.', L',');   // décimales à la française
    return s;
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
constexpr Color card{0.075f, 0.085f, 0.11f};
constexpr Color line{0.18f, 0.20f, 0.26f};
constexpr Color field{0.045f, 0.05f, 0.06f};
constexpr Color btn{0.115f, 0.13f, 0.17f};
constexpr Color blue{0.26f, 0.52f, 1.0f};
constexpr Color blueDeep{0.09f, 0.17f, 0.36f};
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
const RECT kPScenes{10, 68, 270, 880}, kPAddScene{22, 826, 136, 868};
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
const RECT kMacEdit{692, 1022, 860, 1064};   // ouvre l'écran Macros & raccourcis

// --- SIMPLE
const RECT kSPgm{24, 104, 1264, 801};
const RECT kSLogo{1310, 150, 1878, 206}, kSTitle{1310, 218, 1878, 274};
const RECT kSName{1310, 318, 1878, 362}, kSRole{1310, 398, 1878, 442}, kSLogoPick{1310, 454, 1878, 490};
const RECT kSAudioSrc{1310, 584, 1878, 632};
const RECT kSRec{1288, 846, 1900, 940}, kSLive{1288, 956, 1900, 1036};
std::vector<RECT> simpleTiles(int count) {   // count = sources + case « Ajouter »
    std::vector<RECT> v;
    const int w = 170, h = 96;
    for (int i = 0; i < std::min(count, 14); ++i) {
        const int x = 24 + (i % 7) * (w + 8), y = 874 + (i / 7) * (h + 8);
        v.push_back(RECT{x, y, x + w, y + h});
    }
    return v;
}
// Barre d'insertion du mode Simple : Caméra, Vidéo, Image, Musique, Titre, Plein écran
RECT simpleInsert(int k) { return RECT{24 + k * 207, 812, 24 + k * 207 + 199, 864}; }
const RECT kPFull{1250, 538, 1396, 570};   // PRO : bouton « ⛶ Plein écran » à côté de « + Source »
// Panneau « Réglages » d'un média (mode Simple, à la place de l'habillage)
const RECT kAdjCard{1288, 104, 1900, 504}, kAdjClose{1846, 110, 1894, 150};
const RECT kAdjBar{1310, 210, 1878, 230};
const RECT kAdjStart{1310, 276, 1440, 330}, kAdjPlay{1452, 276, 1700, 330}, kAdjLoop{1712, 276, 1878, 330};
const RECT kAdjVol{1420, 360, 1790, 384};
const RECT kAdjAir{1310, 424, 1590, 484}, kAdjDel{1602, 424, 1878, 484};

// ---------------------------------------------------------------- transitions

struct Transition {
    int from = -1, to = -1;   // indices de sources
    float t = 0;              // 0 = from seul, 1 = to seul
    bool autoRun = false, manual = false;
    int step = 0, frames = 15;
    int type = kFade;
    bool active() const { return from >= 0 && to >= 0 && (autoRun || manual); }
};

// ---------------------------------------------------------------- Accueil & projets (maquette 01)

// Un projet = un fichier de réglages dans %LOCALAPPDATA%\Zu\projets\ (+ vignette .png du même nom).
struct ProjectInfo {
    std::string path;
    std::wstring name, opened, thumb;
    int cams = 0;
    bool pro = false;
};

std::wstring nowStamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t b[32];
    swprintf(b, 32, L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return b;
}

// "2026-12-21 13:42" -> « Aujourd'hui, 13:42 », « Hier, 13:42 » ou « 24 nov. »
std::wstring friendlyDate(const std::wstring& s) {
    if (s.size() < 16) return L"jamais ouvert";
    SYSTEMTIME st;
    GetLocalTime(&st);
    FILETIME ft;
    SystemTimeToFileTime(&st, &ft);
    ULARGE_INTEGER now{{ft.dwLowDateTime, ft.dwHighDateTime}};
    SYSTEMTIME d{};
    d.wYear = WORD(_wtoi(s.substr(0, 4).c_str()));
    d.wMonth = WORD(_wtoi(s.substr(5, 2).c_str()));
    d.wDay = WORD(_wtoi(s.substr(8, 2).c_str()));
    SystemTimeToFileTime(&d, &ft);
    ULARGE_INTEGER then{{ft.dwLowDateTime, ft.dwHighDateTime}};
    SYSTEMTIME today = st;
    today.wHour = today.wMinute = today.wSecond = today.wMilliseconds = 0;
    SystemTimeToFileTime(&today, &ft);
    ULARGE_INTEGER midnight{{ft.dwLowDateTime, ft.dwHighDateTime}};
    (void)now;
    const std::wstring hm = s.substr(11, 5);
    if (then.QuadPart >= midnight.QuadPart) return L"Aujourd'hui, " + hm;
    if (then.QuadPart + 864000000000ULL >= midnight.QuadPart) return L"Hier, " + hm;
    static const wchar_t* months[12] = {L"janv.", L"févr.", L"mars", L"avr.", L"mai", L"juin", L"juil.", L"août", L"sept.", L"oct.", L"nov.", L"déc."};
    return std::to_wstring(d.wDay) + L" " + months[std::clamp(int(d.wMonth) - 1, 0, 11)];
}

std::vector<ProjectInfo> listProjects(const std::string& dir) {
    std::vector<ProjectInfo> v;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(widen(dir + "\\*.txt").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return v;
    do {
        ProjectInfo p;
        p.path = dir + "\\" + narrow(fd.cFileName);
        Settings s;
        s.load(p.path);
        p.name = s.project;
        p.opened = s.opened;
        p.cams = s.maxCams;
        p.pro = s.pro;
        p.thumb = widen(p.path.substr(0, p.path.size() - 4) + ".png");
        v.push_back(p);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(v.begin(), v.end(), [](const ProjectInfo& a, const ProjectInfo& b) { return a.opened > b.opened; });
    return v;
}

// Chemin libre pour un nouveau projet : nom de fichier tiré du nom du projet.
std::string newProjectPath(const std::string& dir, const std::wstring& name) {
    std::wstring base;
    for (wchar_t c : name) base.push_back(wcschr(L"\\/:*?\"<>|", c) ? L'_' : c);
    if (base.empty()) base = L"Projet";
    for (int i = 1;; ++i) {
        const std::string p = dir + "\\" + narrow(base + (i > 1 ? L" " + std::to_wstring(i) : L"")) + ".txt";
        if (GetFileAttributesW(widen(p).c_str()) == INVALID_FILE_ATTRIBUTES) return p;
    }
}

// Modèles de production : nom, description, scènes (nom -> caméra), titres, transition, son, logo permanent.
struct Template {
    const wchar_t* name;
    const wchar_t* desc;
    std::vector<Scene> scenes;
    std::vector<QuickTitle> titles;
    int trans;
    bool afv, logo, pro;
};
const std::vector<Template>& templates() {
    static const std::vector<Template> t = {
        {L"Culte", L"4 scènes · audio console fixe · logo permanent",
         {{L"Accueil", L"CAM1", false}, {L"Louange", L"CAM2", false}, {L"Prédication", L"CAM1", true}, {L"Annonces", L"CAM3", true}},
         {{L"Pasteur", L"Prédication · Culte du dimanche"}, {L"Chorale", L"Louange"}, {L"Annonces", L"Vie de l'église"}}, kFade, false, true, false},
        {L"Journal télévisé", L"Plateau, sujets, bandeau infos, défilant",
         {{L"Plateau", L"CAM1", false}, {L"Présentateur", L"CAM2", true}, {L"Invité", L"CAM3", true}},
         {{L"Présentateur", L"Journal"}, {L"Invité", L"Fonction"}}, kCut, true, true, true},
        {L"Conférence", L"Orateur + présentation, PiP",
         {{L"Orateur", L"CAM1", true}, {L"Présentation", L"CAM2", false}, {L"Public", L"CAM3", false}},
         {{L"Orateur", L"Titre de l'intervention"}}, kFade, false, true, false},
        {L"Mariage", L"Générique, musique, ISO activé",
         {{L"Cérémonie", L"CAM1", false}, {L"Les mariés", L"CAM2", true}, {L"Invités", L"CAM3", false}},
         {{L"Les mariés", L"Mariage"}}, kFade, false, false, false},
        {L"Concert", L"6 caméras, replay, AFV désactivé",
         {{L"Scène large", L"CAM1", false}, {L"Chanteur", L"CAM2", false}, {L"Musiciens", L"CAM3", false}, {L"Public", L"CAM4", false}},
         {{L"Artiste", L"Concert"}}, kFade, false, true, true},
        {L"Match de football", L"Score, chrono, replay 15 s",
         {{L"Plan large", L"CAM1", false}, {L"Plan serré", L"CAM2", false}, {L"Tribune", L"CAM3", false}},
         {{L"Équipe A — Équipe B", L"Championnat"}}, kCut, true, true, true},
        {L"Interview", L"2 caméras + plan large, AFV",
         {{L"Invité", L"CAM1", true}, {L"Journaliste", L"CAM2", true}, {L"Plan large", L"CAM3", false}},
         {{L"Invité", L"Fonction"}, {L"Journaliste", L"Rédaction"}}, kCut, true, true, true},
        {L"Émission studio", L"Plateau, invités, macros",
         {{L"Plateau", L"CAM1", false}, {L"Invité 1", L"CAM2", true}, {L"Invité 2", L"CAM3", true}},
         {{L"Animateur", L"Émission"}, {L"Invité", L"Fonction"}}, kFade, true, true, true},
    };
    return t;
}

// Capacités détectées au démarrage (et sur « Relancer le test matériel »).
struct HwInfo {
    std::wstring gpu, encoder, decoder, network, screens, disk, windows, host;
};
HwInfo detectHardware(GpuContext& gpu, const std::string& outDir, const std::string& ip) {
    HwInfo h;
    h.gpu = widen(gpu.adapterName);
    for (const wchar_t* cut : {L"(R)", L"(TM)", L"®"})
        for (auto p = h.gpu.find(cut); p != std::wstring::npos; p = h.gpu.find(cut)) h.gpu.erase(p, wcslen(cut));
    h.gpu += L" · D3D11";
    const auto encs = MfH264Encoder::list();
    if (encs.empty()) h.encoder = L"aucun encodeur matériel";
    else {
        std::wstring e = widen(encs[0].name);
        for (const wchar_t* cut : {L" H264 Encoder MFT", L" H.264 Encoder MFT", L" Encoder MFT", L"®", L"(R)"})
            if (auto p = e.find(cut); p != std::wstring::npos) e.erase(p, wcslen(cut));
        h.encoder = e + L" · H.264";
    }
    h.decoder = L"D3D11VA · matériel";
    // Réseau : carte qui porte l'adresse de la régie, type et débit du lien
    h.network = widen(ip);
    ULONG len = 15000;
    std::vector<uint8_t> buf(len);
    auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, aa, &len) == NO_ERROR) {
        for (auto* a = aa; a; a = a->Next) {
            bool match = false;
            for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                char s[64];
                inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, s, sizeof s);
                match |= ip == s;
            }
            if (!match) continue;
            const std::wstring type = a->IfType == IF_TYPE_IEEE80211 ? L"Wi-Fi" : a->IfType == IF_TYPE_ETHERNET_CSMACD ? L"Ethernet" : L"Réseau";
            const double mbps = double(a->TransmitLinkSpeed) / 1e6;
            h.network = type + (mbps >= 1000 ? fmt(L" %.0f Gb/s", mbps / 1000) : fmt(L" %.0f Mb/s", mbps)) + L" · " + widen(ip);
            break;
        }
    }
    const int mon = GetSystemMetrics(SM_CMONITORS);
    h.screens = std::to_wstring(mon) + (mon > 1 ? L" (régie + sortie PROGRAM possible)" : L" (régie)");
    ULARGE_INTEGER freeB{};
    const std::wstring root = widen(outDir).substr(0, 3);
    if (GetDiskFreeSpaceExW(widen(outDir).c_str(), &freeB, nullptr, nullptr) || GetDiskFreeSpaceExW(root.c_str(), &freeB, nullptr, nullptr))
        h.disk = root + L" · " + fmt(L"%.0f Go libres", double(freeB.QuadPart) / 1e9) + fmt(L" ≈ %.0f h", double(freeB.QuadPart) / (8e6 / 8 * 3600));
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW ov{sizeof ov};
    if (auto f = reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))) f(&ov);
    h.windows = ov.dwBuildNumber >= 22000 ? L"Windows 11" : L"Windows 10";
    char host[128] = {};
    gethostname(host, sizeof host);
    h.host = upper(widen(host));
    return h;
}

// Session en cours : présente tant que la production n'est pas refermée proprement.
struct Session {
    bool found = false;
    std::string project;
    std::wstring name, recPath;
    int cams = 0;
    int minutesAgo = 0;
    double recMo = 0;
};
Session readSession(const std::string& file) {
    Session s;
    std::ifstream f(widen(file).c_str());
    if (!f) return s;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "projet") s.project = v;
        else if (k == "nom") s.name = widen(v);
        else if (k == "rec") s.recPath = widen(v);
        else if (k == "cameras") s.cams = std::atoi(v.c_str());
    }
    s.found = !s.project.empty() && GetFileAttributesW(widen(s.project).c_str()) != INVALID_FILE_ATTRIBUTES;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(widen(file).c_str(), GetFileExInfoStandard, &fa)) {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        const ULONGLONG a = (ULONGLONG(now.dwHighDateTime) << 32) | now.dwLowDateTime;
        const ULONGLONG b = (ULONGLONG(fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
        s.minutesAgo = int((a - b) / 600000000ULL);
    }
    if (!s.recPath.empty() && GetFileAttributesExW(s.recPath.c_str(), GetFileExInfoStandard, &fa))
        s.recMo = double((ULONGLONG(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow) / 1e6;
    return s;
}
void writeSession(const std::string& file, const Settings& cfg, const std::string& recPath, int cams) {
    std::ofstream f(widen(file).c_str());
    f << "projet=" << cfg.path << "\nnom=" << narrow(cfg.project) << "\nrec=" << recPath << "\ncameras=" << cams << "\n";
}

// --- mise en page de l'Accueil
const RECT kHFr{1700, 18, 1772, 66}, kHGear{1786, 18, 1858, 66};
const RECT kHomeBtn{8, 0, 88, 60};   // « ZU » dans la régie : retour à l'accueil
RECT tplRect(int i, int top) {
    const int w = 268, h = 108;
    const int x = 38 + (i % 5) * (w + 14), y = top + (i / 5) * (h + 14);
    return RECT{x, y, x + w, y + h};
}
RECT recentRect(int i, int top) {
    const int w = 334, h = 262;
    const int x = 38 + (i % 4) * (w + 16), y = top + (i / 4) * (h + 16);
    return RECT{x, y, x + w, y + h};
}
RECT roleRect(int i) { return RECT{1470, 140 + i * 98, 1864, 226 + i * 98}; }

// --- écran Sources & appairage (maquette 07)
const RECT kSrcBtn{532, 12, 676, 48};   // bouton « Sources » dans la barre de la régie
const RECT kMedBtn{684, 12, 808, 48};    // bouton « Médias »
const RECT kSBack{20, 14, 146, 62};
const RECT kSLeft{12, 84, 328, 1068};
RECT addRow(int i) { return RECT{24, 132 + i * 56, 316, 178 + i * 56}; }
const RECT kSQr{340, 84, 912, 420};
const RECT kSReq{924, 84, 1500, 420};
const RECT kSReqName{944, 300, 1480, 342}, kSRefuse{944, 356, 1130, 402}, kSAccept{1142, 356, 1480, 402};
const RECT kSTable{340, 432, 1500, 1068};
RECT camRow(int i) { return RECT{352, 492 + i * 66, 1488, 556 + i * 66}; }
RECT camBtn(int i) { const RECT r = camRow(i); return RECT{1356, r.top + 11, 1476, r.bottom - 11}; }
const RECT kSRight{1512, 84, 1908, 1068};
const RECT kSPrev{1530, 130, 1890, 333};
const RECT kSrcName{1530, 372, 1890, 414};
const RECT kSRes{1530, 452, 1704, 494}, kSFps{1716, 452, 1890, 494};
const RECT kSCodec{1530, 532, 1704, 574}, kSBr{1716, 532, 1890, 574};
const RECT kSFreeze{1530, 690, 1890, 732}, kSFall{1530, 772, 1890, 814};
const RECT kSRevoke{1530, 1004, 1890, 1048};
const wchar_t* const kAddKinds[15] = {L"Caméras Zu (Android)", L"Webcam USB", L"Carte d'acquisition HDMI", L"Caméra IP · RTSP",
                                      L"Flux RTMP entrant", L"Flux SRT", L"Capture d'écran", L"Capture de fenêtre", L"Présentation",
                                      L"Image", L"Vidéo", L"Fichier audio · Micro", L"Couleur unie · Texte", L"Page Web", L"NDI"};
bool addKindReady(int i) { return i == 0 || i == 5 || i == 9 || i == 10; }
const int kHeights[3] = {0, 1080, 720};
const int kRates[6] = {4000, 6000, 8000, 10000, 12000, 16000};
const int kFreezes[4] = {250, 500, 1000, 2000};

// --- écran Sorties : diffusion & enregistrement (maquette 08)
const RECT kOLeft{12, 84, 1040, 1068};
const RECT kODirect{846, 104, 932, 146}, kORelay{934, 104, 1022, 146};
const RECT kOProfile{30, 162, 1022, 246};
RECT destCard(int i) { return RECT{30, 258 + i * 216, 1022, 462 + i * 216}; }
RECT destCheck(int i) { const RECT r = destCard(i); return RECT{r.left + 18, r.top + 20, r.left + 50, r.top + 52}; }
RECT destMain(int i) { const RECT r = destCard(i); return RECT{r.right - 136, r.top + 14, r.right - 18, r.top + 56}; }
RECT destForce(int i) { const RECT r = destCard(i); return RECT{r.right - 254, r.top + 14, r.right - 148, r.top + 56}; }
RECT destUrl(int i) { const RECT r = destCard(i); return RECT{r.left + 18, r.top + 92, r.left + 560, r.top + 134}; }
RECT destKey(int i) { const RECT r = destCard(i); return RECT{r.left + 574, r.top + 92, r.right - 146, r.top + 134}; }
RECT destReplace(int i) { const RECT r = destCard(i); return RECT{r.right - 136, r.top + 92, r.right - 18, r.top + 134}; }
const RECT kOAll{30, 984, 1022, 1050};
const RECT kORec{1052, 84, 1908, 432};
const RECT kORecBtn{1680, 100, 1890, 146};
RECT recCard(int i) { return RECT{1070 + i * 278, 176, 1334 + i * 278, 300}; }
const RECT kOHist{1052, 444, 1908, 772};
const RECT kOOpen{1660, 456, 1890, 498};
RECT histRow(int i) { return RECT{1066, 508 + i * 42, 1894, 548 + i * 42}; }
const RECT kOMon{1052, 784, 1908, 1068};
const RECT kOScreen{1700, 820, 1890, 864}, kOMonitor{1700, 904, 1890, 948};

struct HistItem { std::wstring name, path; uint64_t size = 0; FILETIME when{}; };

std::wstring clipboardText() {
    std::wstring s;
    if (!OpenClipboard(nullptr)) return s;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) { s = p; GlobalUnlock(h); }
    }
    CloseClipboard();
    s.erase(std::remove_if(s.begin(), s.end(), [](wchar_t c) { return c == L'\r' || c == L'\n' || c == L'\t'; }), s.end());
    return s;
}

// --- écran Mélangeur audio (maquette 06)
const RECT kMConsole{420, 16, 600, 60}, kMAfv{604, 16, 840, 60};
const RECT kMLufs{1190, 14, 1530, 62};
const RECT kMIn{12, 84, 1460, 712};
RECT mixStrip(int k) { return RECT{30 + k * 118, 118, 140 + k * 118, 696}; }
constexpr float kMFadTop = 192, kMFadBot = 588;
const RECT kMBus{12, 724, 1460, 1068};
const RECT kMPgm{30, 764, 170, 1056}, kMCasque{180, 764, 320, 1056}, kMIso{330, 764, 470, 1056};
constexpr float kMBusTop = 830, kMBusBot = 960;
const RECT kMIntercom{490, 764, 1442, 900}, kMPcInfo{490, 916, 1442, 1056};
const RECT kMDet{1472, 84, 1908, 1068};
constexpr float kMSlX0 = 1640, kMSlX1 = 1800;
RECT mixSlider(int k) { return RECT{1490, 168 + k * 42, 1890, 204 + k * 42}; }   // 0 gain, 1 décalage, 2 panoramique
const RECT kMHpf{1490, 298, 1690, 330}, kMGate{1700, 298, 1890, 330};
const RECT kMEq{1490, 376, 1890, 560};
RECT mixComp(int k) { return RECT{1490 + k * 100, 604, 1582 + k * 100, 648}; }
const RECT kMRoutePgm{1490, 734, 1650, 766}, kMRouteCasque{1660, 734, 1890, 766};
const RECT kMReset{1490, 1000, 1890, 1046};
const RECT kPMixBtn{70, 894, 156, 922};
const RECT kSMixBtn{1640, 526, 1884, 556};
const float kCompThr[] = {0, -30, -24, -18, -12, -6};
const float kCompRatio[] = {2, 3, 4, 6, 10};
const float kCompAtk[] = {1, 5, 10, 20, 50};
const float kCompRel[] = {50, 120, 250, 500};

float faderY(float db, float top, float bot) { return bot - (db <= -60 ? 0.f : (std::min(db, 10.f) + 60) / 70.f) * (bot - top); }
float yToDb(float y, float top, float bot) {
    float db = std::clamp((bot - y) / (bot - top), 0.f, 1.f) * 70 - 60;
    if (db < -59) return -60;
    if (std::fabs(db) < 0.8f) return 0;
    return std::round(db * 2) / 2;
}
float eqX(double f) { return float(kMEq.left) + float((std::log10(f) - std::log10(20.0)) / 3.0) * float(kMEq.right - kMEq.left); }
float eqY(double db) { return float(kMEq.top + kMEq.bottom) / 2 - float(db / 15.0) * float(kMEq.bottom - kMEq.top) / 2; }

// --- écran Médias & playlists (maquette 10)
const RECT kDImport{1640, 14, 1906, 62};
const RECT kDLib{12, 84, 566, 1068};
RECT medFilterBtn(int k) { return RECT{196 + k * 92, 98, 282 + k * 92, 140}; }
RECT medTile(int i) { return RECT{30 + (i % 2) * 268, 156 + (i / 2) * 204, 286 + (i % 2) * 268, 300 + (i / 2) * 204}; }
const RECT kDPlayer{578, 84, 1396, 732};
const RECT kDVideo{596, 128, 1378, 568};
const RECT kDBar{690, 584, 1290, 616};
RECT medBtn(int k) { const int x = 742 + k * 84; return k == 2 ? RECT{x, 624, x + 76, 700} : RECT{x + 6, 630, x + 70, 694}; }
const RECT kDLaunch{1172, 636, 1378, 692};
const RECT kDInfo{578, 744, 1396, 1068};
const RECT kDPl{1408, 84, 1908, 1068};
RECT plRow(int i) { return RECT{1426, 128 + i * 54, 1890, 176 + i * 54}; }
constexpr int kPlMax = 8;
RECT plOpt(int k) { return RECT{1426, 656 + k * 40, 1890, 692 + k * 40}; }   // 0 suivant auto, 1 boucle
const RECT kDPlEnd{1426, 790, 1890, 834};
const RECT kDSound{1426, 880, 1890, 924};

// --- écran Titres & habillage (maquette 05)
const RECT kTitBtn{816, 12, 940, 48};      // bouton « Titres » dans la barre de la régie
const RECT kMacBtn{948, 12, 1072, 48};     // bouton « Macros »
const RECT kTImport{1060, 14, 1318, 62}, kTExport{1328, 14, 1450, 62}, kTPvw{1460, 14, 1660, 62}, kTAir{1670, 14, 1906, 62};
const RECT kTLib{12, 84, 386, 1068};
RECT tplTile(int i) { return RECT{28 + (i % 2) * 180, 130 + (i / 2) * 170, 196 + (i % 2) * 180, 230 + (i / 2) * 170}; }
const RECT kTCard{398, 84, 1514, 786};
const RECT kTPrev{418, 100, 1494, 705};
const RECT kTPlay{418, 722, 618, 768};
const RECT kTLine{636, 738, 1000, 752};
const RECT kTData{398, 798, 1514, 1068};
const RECT kTCsv{1330, 806, 1496, 846}, kTAddRow{1170, 806, 1320, 846};
constexpr int kTRows = 5;
RECT tdName(int i) { return RECT{416, 880 + i * 38, 800, 914 + i * 38}; }
RECT tdRole(int i) { return RECT{808, 880 + i * 38, 1300, 914 + i * 38}; }
RECT tdPvw(int i) { return RECT{1308, 880 + i * 38, 1392, 914 + i * 38}; }
RECT tdAir(int i) { return RECT{1400, 880 + i * 38, 1496, 914 + i * 38}; }
const RECT kTStyle{1526, 84, 1908, 1068};
const RECT kTNameSz{1544, 178, 1712, 222}, kTRoleSz{1726, 178, 1890, 222};
RECT tSwatch(int k) { return RECT{1544 + k * 54, 266, 1588 + k * 54, 310}; }
const RECT kTBgBtn{1544, 362, 1712, 406}, kTPosBtn{1726, 362, 1890, 406};
const RECT kTAnimBtn{1544, 456, 1712, 500}, kTHoldBtn{1726, 456, 1890, 500};
const RECT kTCountBtn{1544, 550, 1890, 594};
const RECT kTName{1544, 652, 1890, 696}, kTRole{1544, 736, 1890, 780};

// --- écran Macros & raccourcis (maquette 12)
const RECT kKTest{1440, 14, 1700, 62}, kKSave{1712, 14, 1906, 62};
const RECT kKList{12, 84, 342, 1068};
RECT macRow(int i) { return RECT{24, 124 + i * 58, 330, 174 + i * 58}; }
constexpr int kMacMax = 12;
const RECT kKNew{24, 1004, 330, 1052};
const RECT kKMain{354, 84, 1498, 1068};
const RECT kKName{372, 122, 900, 178};
constexpr int kStepMax = 12;
RECT stepRow(int i) { return RECT{372, 196 + i * 62, 1480, 250 + i * 62}; }
RECT stepNum(int i) { const RECT r = stepRow(i); return RECT{r.left + 10, r.top + 9, r.left + 46, r.top + 45}; }
RECT stepBadge(int i) { const RECT r = stepRow(i); return RECT{r.left + 58, r.top + 10, r.left + 198, r.bottom - 10}; }
RECT stepDesc(int i) { const RECT r = stepRow(i); return RECT{r.left + 212, r.top, r.right - 250, r.bottom}; }
RECT stepVal(int i) { const RECT r = stepRow(i); return RECT{r.right - 240, r.top, r.right - 60, r.bottom}; }
RECT stepDel(int i) { const RECT r = stepRow(i); return RECT{r.right - 52, r.top, r.right, r.bottom}; }
const RECT kKDelMac{1250, 1010, 1480, 1052};
const RECT kKTrig{1510, 84, 1908, 420};
const RECT kKKey{1810, 120, 1890, 160};
const RECT kKShort{1510, 432, 1908, 1068};

// --- écran Instant Replay (maquette 11)
const RECT kRepBtn{1080, 12, 1180, 48};     // bouton « Replay » dans la barre de la régie
const RECT kRMain{12, 84, 1150, 836};
const RECT kRVideo{30, 128, 1132, 748};
const RECT kRBar{100, 762, 1060, 784};
const RECT kRIn{30, 792, 214, 830}, kROut{222, 792, 406, 830};
RECT repSpeedBtn(int k) { return RECT{512 + k * 92, 792, 596 + k * 92, 830}; }
const RECT kRBuf{12, 848, 1150, 1068};
constexpr float kRLaneX0 = 250, kRLaneX1 = 1132;
const RECT kRQuick{1162, 84, 1908, 560};
RECT repBackBtn(int k) { return RECT{1180 + (k % 2) * 360, 124 + (k / 2) * 86, 1530 + (k % 2) * 360, 200 + (k / 2) * 86}; }
const RECT kRAir{1180, 302, 1890, 374}, kRLive{1180, 386, 1890, 446};
const RECT kRBadge{1180, 458, 1890, 496}, kRAuto{1180, 504, 1890, 542};
const RECT kRClips{1162, 572, 1908, 1068};
const RECT kRSave{1700, 586, 1890, 630};
RECT clipRow(int i) { return RECT{1180, 646 + i * 54, 1890, 694 + i * 54}; }
constexpr int kClipMax = 6;
const int kRepBacks[4] = {5, 10, 15, 30};
const float kRepSpeeds[4] = {1.f, 0.75f, 0.5f, 0.25f};

// --- écran Réglages, appareils & rôles (maquette 13)
const RECT kSetBtn{1186, 12, 1234, 48};     // ⚙ dans la barre de la régie
const RECT kGNav{12, 84, 330, 1068};
RECT navRow(int i) { return RECT{24, 98 + i * 54, 318, 146 + i * 54}; }
constexpr int kNavCount = 10;
const RECT kGPerm{342, 84, 1390, 664};
float permColX(int c) { return 770.f + float(c) * 150.f; }
RECT permCell(int r, int c) { const int x = int(permColX(c)); return RECT{x - 70, 186 + r * 44, x + 70, 226 + r * 44}; }
const RECT kGDev{342, 676, 1390, 1068};
// Réglages → Réseau : écrans distants (maquettes 14 / 15)
const RECT kGRCodes{1150, 800, 1372, 840}, kGRMsg{360, 980, 1110, 1024}, kGRSend{1120, 980, 1240, 1024}, kGRClear{1250, 980, 1372, 1024};
RECT devRow(int i, int top) { return RECT{360, top + i * 56, 1372, top + 48 + i * 56}; }
RECT devRole(const RECT& r) { return RECT{r.left + 270, r.top + 6, r.left + 430, r.bottom - 6}; }
RECT devRevoke(const RECT& r) { return RECT{r.right - 150, r.top + 6, r.right, r.bottom - 6}; }
const RECT kGPerf{1402, 84, 1908, 424};
const RECT kGBitrate{1420, 288, 1890, 328}, kGLatency{1420, 366, 1890, 406};
const RECT kGSec{1402, 436, 1908, 720};
const RECT kGCode{1420, 552, 1890, 590}, kGManual{1420, 598, 1890, 636};
const RECT kGNet{1402, 732, 1908, 1068};
const RECT kGFw{1420, 1006, 1890, 1050};
const RECT kGMain{342, 84, 1390, 1068};
const RECT kGDir{360, 156, 1000, 204}, kGDirPick{1012, 156, 1180, 204}, kGDirOpen{1192, 156, 1372, 204};
const RECT kGBitrate2{360, 262, 700, 310};
const RECT kGLogOpen{360, 1008, 760, 1052};
const RECT kGKeys{360, 300, 700, 348};
const int kBitrates[5] = {6000, 8000, 12000, 16000, 20000};
const int kLatencies[6] = {80, 120, 200, 300, 500, 800};

// --- éditeur de scène & couches (maquette 04)
const RECT kPCompose{144, 826, 258, 868};   // panneau SCÈNES (PRO) : ouvrir l'éditeur
const RECT kEBack{12, 14, 112, 58}, kEName{124, 14, 440, 58}, kENew{450, 14, 580, 58};
const RECT kEAlign{850, 14, 1060, 58}, kESnap{1070, 14, 1200, 58}, kESafe{1210, 14, 1336, 58};
const RECT kEUndo{1380, 14, 1480, 58}, kEDel{1490, 14, 1700, 58}, kEPvw{1710, 14, 1906, 58};
const RECT kELeft{12, 84, 358, 1068};
const RECT kEGlobal0{26, 124, 344, 164}, kEGlobal1{26, 170, 344, 210};
RECT edRow(int k) { return RECT{26, 256 + k * 46, 344, 298 + k * 46}; }   // couches de la scène, l'avant en haut
constexpr int kERows = 13;
const RECT kEUp{26, 912, 130, 954}, kEDown{136, 912, 240, 954}, kERemove{246, 912, 344, 954};
const RECT kEAdd{26, 962, 182, 1004}, kEDup{190, 962, 344, 1004};
const RECT kEBg{26, 1012, 344, 1054};
const RECT kECard{370, 84, 1490, 728};
const RECT kECanvas{396, 108, 1464, 709};   // 1068×601 : l'image 1920×1080 à l'échelle 0,556
const RECT kELayouts{370, 740, 1490, 952};
RECT edPreset(int k) { const int x = 386 + k * 183; return RECT{x, 780, x + 173, 940}; }
const RECT kEHelp{370, 964, 1490, 1068};
const RECT kERight{1502, 84, 1908, 1068};
const RECT kESrc{1520, 122, 1890, 164};
RECT edFieldRect(int f) {
    if (f < 5) { const int col = f % 2, row = f / 2; return RECT{1520 + col * 190, 222 + row * 80, 1700 + col * 190, 262 + row * 80}; }
    const int k = f - 5;
    return RECT{1520 + k * 94, 488, 1606 + k * 94, 528};
}
const RECT kEVis{1710, 382, 1890, 422};
const RECT kEFill{1520, 548, 1700, 588}, kEFull{1710, 548, 1890, 588}, kENoCrop{1520, 598, 1890, 638};
const wchar_t* const kAlignNames[6] = {L"centrer", L"à gauche", L"à droite", L"en haut", L"en bas", L"coin bas-droit"};
// Poignée k (2..5 coins, 6..9 côtés) d'une couche, en coordonnées d'écran.
void edHandle(const CompoLayer& l, int k, float& hx, float& hy) {
    const float s = float(kECanvas.right - kECanvas.left) / float(W);
    const float x0 = float(kECanvas.left) + float(l.x) * s, y0 = float(kECanvas.top) + float(l.y) * s;
    const float x1 = x0 + float(l.w) * s, y1 = y0 + float(l.h) * s, xm = (x0 + x1) / 2, ym = (y0 + y1) / 2;
    switch (k) {
        case 2: hx = x0; hy = y0; break;
        case 3: hx = x1; hy = y0; break;
        case 4: hx = x1; hy = y1; break;
        case 5: hx = x0; hy = y1; break;
        case 6: hx = xm; hy = y0; break;
        case 7: hx = x1; hy = ym; break;
        case 8: hx = xm; hy = y1; break;
        default: hx = x0; hy = ym; break;
    }
}

// --- écran Supervision & calibration (maquette 09)
const RECT kSupBtn{1240, 12, 1288, 48};     // bouton « supervision » dans la barre de la régie
const RECT kVExport{1640, 14, 1906, 62};
const RECT kVTable{12, 152, 1908, 452};
constexpr int kVRows = 6;
const RECT kVRegie{12, 464, 1230, 1068};
RECT supTile(int i) { const int x = 30 + (i % 5) * 238, y = 498 + (i / 5) * 120; return RECT{x, y, x + 226, y + 108}; }
const RECT kVChart{30, 776, 1212, 1052};
const RECT kVCal{1242, 464, 1908, 776};
const RECT kVFlash{1260, 500, 1500, 624};
const RECT kVLat{1260, 632, 1572, 716}, kVAv{1584, 632, 1896, 716};
const RECT kVCalCam{1260, 724, 1500, 764}, kVCalRun{1510, 724, 1740, 764}, kVCalApply{1750, 724, 1896, 764};
const RECT kVLog{1242, 788, 1908, 1068};

struct PendView { std::string key, ip, caps, stat; std::wstring model, cam; int count = 0; };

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

    Prefs prefs;
    prefs.file = appData + "\\reglages.txt";
    prefs.load();
    Options opt;
    opt.latencyMs = prefs.latencyMs;   // la ligne de commande garde la priorité
    opt.bitrate = prefs.bitrateK * 1000;
    opt.outDir = prefs.outDir;
    if (!parse(argc, argv, opt)) {
        MessageBoxW(nullptr, L"Options : --srt PORT, --file MEDIA, --latency MS, --bitrate KBPS, --out-dir DOSSIER", L"Zu Régie", MB_ICONINFORMATION);
        return 1;
    }
    if (opt.outDir.empty()) opt.outDir = knownFolder(FOLDERID_Videos) + "\\Zu";
    // Projets : un fichier par production ; l'ancien réglage unique (regie.txt) devient un projet.
    const std::string projDir = appData + "\\projets", sessionFile = appData + "\\session.txt";
    CreateDirectoryW(widen(projDir).c_str(), nullptr);
    if (listProjects(projDir).empty() && GetFileAttributesW(widen(appData + "\\regie.txt").c_str()) != INVALID_FILE_ATTRIBUTES) {
        Settings old;
        old.load(appData + "\\regie.txt");
        old.path = newProjectPath(projDir, old.project);
        if (old.opened.empty()) old.opened = nowStamp();
        old.save();
    }
    Settings cfg;   // projet ouvert (vide tant qu'on est à l'accueil)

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
    std::printf("Zu Régie v0.3.15 — GPU : %s\n", gpu.adapterName.c_str());
    Compositor comp;
    if (!comp.init(gpu, W, H)) return fatal(L"Initialisation du compositeur impossible.");
    auto uiTex = comp.createBgra(), mixA = comp.createBgra(), mixB = comp.createBgra(), titleTex = comp.createBgra(),
         badgeTex = comp.createBgra(), blackTex = comp.createBgra(), chromeTex = comp.createBgra(), repTex = comp.createBgra();
    Ui ui, over, titleUi, badgeUi, repUi;   // ui : décor (chromeTex, redessiné ~10 fois/s) ; over : étiquettes sur les vidéos (chaque image)
    Quad quad;
    if (!uiTex || !mixA || !mixB || !titleTex || !badgeTex || !blackTex || !chromeTex || !ui.init(gpu, chromeTex.Get()) || !over.init(gpu, uiTex.Get()) || !titleUi.init(gpu, titleTex.Get()) ||
        !badgeUi.init(gpu, badgeTex.Get()) || !quad.init(gpu) || !repTex || !repUi.init(gpu, repTex.Get()))
        return fatal(L"Initialisation de l'interface impossible.");
    comp.clear(blackTex.Get());
    {   // habillage « REPLAY » (maquette 11), en bas à droite de PROGRAM
        repUi.begin();
        repUi.clear(Color{0, 0, 0, 0});
        const float w = repUi.measure(L"REPLAY", Font::Huge) + 70;
        repUi.fill(rf(float(W) - 96 - w, float(H) - 190, float(W) - 96, float(H) - 96), Color{0.03f, 0.035f, 0.045f, 0.88f}, 10);
        repUi.fill(rf(float(W) - 96 - w, float(H) - 190, float(W) - 96 - w + 12, float(H) - 96), Color{0.92f, 0.22f, 0.24f, 1}, 4);
        repUi.text(L"REPLAY", rf(float(W) - 84 - w, float(H) - 190, float(W) - 96, float(H) - 96), Font::Huge, Color{1, 1, 1, 1}, Align::Center);
        repUi.end();
    }
    std::vector<ComPtr<ID3D11Texture2D>> nv12Ring;
    for (int i = 0; i < 8; ++i) nv12Ring.push_back(comp.createNv12());
    ComPtr<ID3D11Texture2D> thumbTex;   // vignette des projets (480x270)
    {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = 480;
        d.Height = 270;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        gpu.device->CreateTexture2D(&d, nullptr, &thumbTex);
    }

    Registry reg;
    for (auto& f : opt.files) addMediaFile(gpu, reg, widen(f));
    srt_startup();
    // Appairage : appareil connu -> régie ; bon code -> accepté d'office ; sinon demande de connexion (écran Sources).
    Pairing pairing;
    pairing.file = appData + "\\appareils.txt";
    pairing.load();
    pairing.codeRequired = prefs.codeRequired;
    pairing.manualAccept = prefs.manualAccept;
    pairing.newCode();
    auto admit = [&](std::unique_ptr<Source> s) {   // appelé depuis les fils SRT
        std::string id, role, cam;
        splitLabel(s->label(), id, role, cam);
        const std::string ip = id.substr(id.find('@') + 1);
        std::string key = sidField(s->streamId, "u");
        if (key.empty()) key = "ip:" + ip;
        {
            std::lock_guard<std::mutex> lk(pairing.mu);
            if (pairing.refused.count(key)) {
                s->sendControl("ZU REFUSE");
                pairing.refusing.emplace_back(std::move(s), std::chrono::steady_clock::now());
                return;
            }
            if (!pairing.find(key)) {
                const std::string k = sidField(s->streamId, "k");
                if (!k.empty() && (k == pairing.code || k == pairing.prev)) {
                    Device d;
                    d.key = key;
                    d.model = widen(sidField(s->streamId, "n"));
                    pairing.known.push_back(d);
                    pairing.save();
                    pairing.newCode();   // code à usage unique
                    pairing.notice = L"Caméra appairée par code : " + (d.model.empty() ? upper(widen(cam)) : d.model);
                    std::printf("[appairage] %s accepté par code\n", key.c_str());
                } else if (pairing.codeRequired) {   // Réglages : code d'accès obligatoire
                    pairing.notice = L"Appareil refusé (code d'accès obligatoire) : " + (sidField(s->streamId, "n").empty() ? upper(widen(cam)) : widen(sidField(s->streamId, "n")));
                    std::printf("[appairage] %s refusé : pas de code\n", key.c_str());
                    s->sendControl("ZU REFUSE");
                    pairing.refusing.emplace_back(std::move(s), std::chrono::steady_clock::now());
                    return;
                } else if (!pairing.manualAccept) {   // Réglages : acceptation automatique
                    Device d;
                    d.key = key;
                    d.model = widen(sidField(s->streamId, "n"));
                    pairing.known.push_back(d);
                    pairing.save();
                    pairing.notice = L"Caméra acceptée automatiquement : " + (d.model.empty() ? upper(widen(cam)) : d.model);
                    std::printf("[appairage] %s accepté automatiquement\n", key.c_str());
                } else {
                    auto it = std::find_if(pairing.pending.begin(), pairing.pending.end(), [&](const Pairing::Pending& p) { return p.key == key; });
                    if (it == pairing.pending.end()) {
                        Pairing::Pending p;
                        p.key = key;
                        p.ip = ip;
                        p.caps = sidField(s->streamId, "c");
                        p.model = widen(sidField(s->streamId, "n"));
                        p.cam = upper(widen(cam));
                        p.since = std::chrono::steady_clock::now();
                        pairing.pending.push_back(std::move(p));
                        it = pairing.pending.end() - 1;
                        pairing.notice = L"Demande de connexion : " + (it->model.empty() ? it->cam : it->model) + L" — écran Sources";
                        std::printf("[appairage] demande de %s (%s)\n", key.c_str(), ip.c_str());
                    }
                    s->sendControl("ZU WAIT");
                    it->srcs.push_back(std::move(s));
                    return;
                }
            }
        }
        {   // Réglages : « vu à 07:42 »
            SYSTEMTIME st;
            GetLocalTime(&st);
            wchar_t b[16];
            swprintf(b, 16, L"%02u:%02u", st.wHour, st.wMinute);
            std::lock_guard<std::mutex> lk(pairing.mu);
            pairing.seen[key] = b;
        }
        reg.add(std::move(s));
    };
    std::vector<std::unique_ptr<SrtListener>> listeners;
    for (int port : opt.srtPorts) {
        auto l = std::make_unique<SrtListener>();
        if (!l->start(gpu, port, opt.latencyMs, [&](std::unique_ptr<Source> s) { admit(std::move(s)); }))
            return fatal(L"Port SRT déjà utilisé : une autre régie est peut-être ouverte.");
        listeners.push_back(std::move(l));
    }
    Beacon beacon;
    beacon.start(opt.srtPorts);
    const std::string ip = localIp();
    HwInfo hw = detectHardware(gpu, opt.outDir, ip);
    Session lastSession = readSession(sessionFile);
    if (lastSession.found) std::printf("[projet] production interrompue détectée : %s\n", lastSession.project.c_str());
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
    AudioMixer mixer;
    mixer.startDevices();
    // Voie du mélangeur d'une caméra ; une nouvelle voie en console fixe est coupée sauf la source du son du projet.
    auto mixCh = [&](const std::wstring& name) -> MixerInput& {
        const std::string id = narrow(name);
        if (MixerInput* m = mixer.find(id)) return *m;
        MixerInput& m = mixer.input(id, name, L"AAC", true);
        m.s.mute = !cfg.afv && !cfg.audioFixed.empty() && name != cfg.audioFixed;
        return m;
    };
    auto mediaCh = [&](const Camera& c) -> MixerInput& {   // voie « lecteur » d'un média qui a du son
        const std::string id = narrow(c.name);
        if (MixerInput* m = mixer.find(id)) return *m;
        MixerInput& m = mixer.input(id, c.name, L"lecteur", false);
        m.s.follow = !(c.video && c.video->audioOnly());   // une vidéo s'entend à l'antenne ; un fichier son est indépendant
        return m;
    };
    auto fixAudio = [&](const std::wstring& name) {   // « son fixe » : seule cette caméra est ouverte
        cfg.audioFixed = name;
        for (auto& m : mixer.inputs) if (m->camera) m->s.mute = m->id != narrow(name);
    };
    mixer.onAac = [&](const uint8_t* a, size_t n, int64_t pos) {
        const int64_t pts = pos * 90000 / kMixRate + rec.audioOffset;
        if (pts <= rec.lastAudioPts) return;
        std::lock_guard<std::mutex> lk(rec.muxMu);
        if (rec.mux && !rec.recWaitKey) rec.mux->writeAudio(a, n, pts);
        for (auto* d : rec.outs) d->audio(a, n, pts);
        rec.lastAudioPts = pts;
    };
    // ------------------------------------------------ mélangeur audio (maquette 06)
    bool mixView = false;
    std::string selMix;
    int mixDrag = 0;          // 1 fader voie, 2 PROGRAM, 3 casque, 4 gain, 5 décalage, 6 panoramique, 7 bande d'égaliseur
    std::string mixDragId;
    int mixBand = -1;
    auto mixStrips = [&](const std::vector<Camera>& cs) {   // caméras à l'écran, puis micro et son du PC
        std::vector<MixerInput*> v;
        for (auto& c : cs) {
            if (v.size() >= 10) break;
            if (c.main && !c.media) v.push_back(&mixCh(c.name));
            else if (c.media && c.video && c.video->hasAudio()) v.push_back(&mediaCh(c));
        }
        for (const char* id : {"MICRO", "PC"}) if (MixerInput* m = mixer.find(id)) v.push_back(m);
        return v;
    };
    auto saveMix = [&] { if (!cfg.path.empty()) { cfg.mixLines = mixer.save(); cfg.save(); } };
    auto mixDragTo = [&](int x, int y) {
        MixerInput* m = mixer.find(mixDragId);
        const float fx = float(x), fy = float(y);
        const float t = std::clamp((fx - kMSlX0) / (kMSlX1 - kMSlX0), 0.f, 1.f);
        switch (mixDrag) {
            case 1: if (m) m->s.fader = yToDb(fy, kMFadTop, kMFadBot); break;
            case 2: mixer.pgm.fader = yToDb(fy, kMBusTop, kMBusBot); break;
            case 3: mixer.casque.fader = yToDb(fy, kMBusTop, kMBusBot); break;
            case 4: if (m) m->s.gain = std::round((t * 40 - 20) * 2) / 2; break;
            case 5: if (m) m->s.delayMs = int(std::round(t * 50)) * 10; break;
            case 6: if (m) { m->s.pan = std::round((t * 2 - 1) * 20) / 20; if (std::fabs(m->s.pan) < 0.08f) m->s.pan = 0; } break;
            case 7:
                if (m && mixBand >= 0) {
                    const float mid = float(kMEq.top + kMEq.bottom) / 2, half = float(kMEq.bottom - kMEq.top) / 2;
                    float db = std::clamp((mid - fy) / half * 15.f, -12.f, 12.f);
                    db = std::round(db * 2) / 2;
                    m->s.eq[mixBand] = std::fabs(db) < 0.6f ? 0.f : db;
                }
                break;
            default: break;
        }
    };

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

    // Journal des événements (maquette 09) : messages de la régie, transitions, mesures.
    struct EventLine { std::wstring t, s; bool warn = false; };
    std::deque<EventLine> events;
    std::map<std::string, std::deque<float>> lagHist;   // retard à l'arrivée par caméra, une valeur par seconde
    auto logEvent = [&](const std::wstring& s, bool warn = false) {
        if (!events.empty() && events.front().s == s) return;
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t b[16];
        swprintf(b, 16, L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
        events.push_front({b, s, warn});
        if (events.size() > 500) events.pop_back();
    };
    auto say = [&](const std::wstring& s) {
        status = s;
        statusUntil = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        const bool warn = s.find(L"coupée") != std::wstring::npos || s.find(L"Perte") != std::wstring::npos || s.find(L"impossible") != std::wstring::npos ||
                          s.find(L"refusé") != std::wstring::npos || s.find(L"illisible") != std::wstring::npos;
        logEvent(s, warn);
    };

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
            {
                std::lock_guard<std::mutex> lk(reg.mu);
                if (tr.from >= 0 && tr.from < int(reg.cams.size()) && tr.to < int(reg.cams.size()))
                    logEvent(std::wstring(tr.type >= 0 && tr.type < kTransCount ? kTransNames[tr.type] : L"AUTO") + L" " + reg.cams[size_t(tr.from)].name + L" → " + reg.cams[size_t(tr.to)].name);
            }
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
    // ------------------------------------------------ médias & playlists (maquette 10)
    bool medView = false;
    std::string selMed;      // id de la source média choisie
    int medFilter = 0;       // 0 tout, 1 vidéos, 2 audio, 3 images
    int plIdx = -1;          // élément de playlist en cours à l'antenne
    auto medKind = [](const Camera& c) { return !c.video ? 3 : c.video->audioOnly() ? 2 : 1; };
    auto medList = [&](const std::vector<Camera>& cs) {   // indices des médias visibles avec le filtre
        std::vector<int> v;
        for (int i = 0; i < int(cs.size()); ++i)
            if (cs[size_t(i)].media && !cs[size_t(i)].replay && !cs[size_t(i)].compo && (medFilter == 0 || medKind(cs[size_t(i)]) == medFilter)) v.push_back(i);
        return v;
    };
    auto indexByPath = [](const std::vector<Camera>& cs, const std::wstring& p) {
        for (int i = 0; i < int(cs.size()); ++i) if (cs[size_t(i)].media && cs[size_t(i)].path == p) return i;
        return -1;
    };
    auto indexById = [](const std::vector<Camera>& cs, const std::string& id) {
        for (int i = 0; i < int(cs.size()); ++i) if (cs[size_t(i)].id == id) return i;
        return -1;
    };
    auto mmss = [](double s) {
        const int t = int(std::max(0.0, s));
        return t >= 3600 ? hms(t) : wfmt(L"%d:%02d", t / 60, t % 60);
    };
    // Met un élément de la playlist à l'antenne, depuis le début.
    auto playItem = [&](const std::vector<Camera>& cs, int k) {
        if (k < 0 || k >= int(cfg.playlist.size())) return false;
        const int i = indexByPath(cs, cfg.playlist[size_t(k)]);
        if (i < 0) return false;
        if (VideoFileSource* v = cs[size_t(i)].video) { v->loop = !cfg.plAuto; v->seek(0); v->play(); }
        plIdx = k;
        selMed = cs[size_t(i)].id;
        if (i != pgm) startTransition(i, cfg.trans, cfg.autoMs);
        std::printf("[playlist] %d : %s\n", k + 1, narrow(cs[size_t(i)].name).c_str());
        return true;
    };
    // ------------------------------------------------ titres & habillage (maquette 05)
    bool titView = false;
    auto prevT0 = std::chrono::steady_clock::now() - std::chrono::hours(1);   // « Lire l'animation » de l'aperçu
    static const wchar_t* kTStyleNames[6] = {L"Lower third", L"Breaking News", L"Texte défilant", L"Heure", L"Compte à rebours", L"Générique"};
    static const Color kTColors[5] = {{0.79f, 0.06f, 0.2f, 1}, {0.06f, 0.1f, 0.24f, 1}, {0.83f, 0.64f, 0.12f, 1}, {0.05f, 0.5f, 0.3f, 1}, {0.95f, 0.95f, 0.96f, 1}};
    auto tInk = [&](int c) { return c == 2 || c == 4 ? Color{0.06f, 0.07f, 0.09f, 1} : Color{1, 1, 1, 1}; };
    auto titleLive = [&] { return cfg.tStyle >= 2 && cfg.tStyle <= 4; };   // contenu qui bouge : redessiné à chaque image
    // Dessine le titre du projet dans titleUi (image 1920x1080 transparente). t = secondes depuis l'entrée.
    auto renderTitle = [&](double t) {
        Ui& u = titleUi;
        u.begin();
        u.clear(Color{0, 0, 0, 0});
        const Color band = kTColors[cfg.tColor], ink = tInk(cfg.tColor);
        const Color under{0.07f, 0.075f, 0.09f, float(cfg.tBg) / 100.f};
        const float ns = float(cfg.tNameSz), rs = float(cfg.tRoleSz);
        const float hn = ns * 1.7f, hr = cfg.titleRole.empty() ? 0.f : rs * 2.f;
        const float fw = float(W), fh = float(H);
        auto place = [&](float w, float h, float& x, float& y) {   // position choisie : bas gauche, bas centre, haut gauche
            x = cfg.tPos == 1 ? (fw - w) / 2 : 120.f;
            y = cfg.tPos == 2 ? 110.f : fh - 120.f - h;
        };
        switch (cfg.tStyle) {
        case 1: {   // Breaking News : bandeau sur toute la largeur, étiquette à gauche
            const float y = cfg.tPos == 2 ? 110.f : fh - 110.f - hn - hr;
            const std::wstring tag = L"INFO";
            const float tw = u.measureSized(tag, ns * 0.8f, true) + 60;
            u.fill(rf(0, y, fw, y + hn), Color{0.97f, 0.97f, 0.98f, 1});
            u.fill(rf(0, y, 80 + tw, y + hn), band);
            u.textSized(tag, rf(40, y, 80 + tw, y + hn), ns * 0.8f, true, ink, Align::Center);
            u.textSized(cfg.titleName, rf(110 + tw, y, fw - 60, y + hn), ns, true, Color{0.06f, 0.07f, 0.09f, 1});
            if (hr > 0) {
                u.fill(rf(0, y + hn, fw, y + hn + hr), under);
                u.textSized(cfg.titleRole, rf(110 + tw, y + hn, fw - 60, y + hn + hr), rs, false, colors::text);
            }
            break;
        }
        case 2: {   // Texte défilant : bande en bas, étiquette fixe, texte qui défile de droite à gauche
            const float h = rs * 2.1f;
            const float y = cfg.tPos == 2 ? 80.f : fh - 70.f - h;
            u.fill(rf(0, y, fw, y + h), under);
            const std::wstring tag = cfg.titleRole.empty() ? L"INFOS" : cfg.titleRole;
            const float tw = u.measureSized(tag, rs * 0.9f, true) + 60;
            const std::wstring msg = cfg.titleName + L"     •     ";
            const float mw = std::max(1.f, u.measureSized(msg, rs, false));
            const float speed = 150.f;   // px/s
            float x = fw - float(std::fmod(t * speed, double(fw - tw + mw)));
            for (float xx = x; xx < fw; xx += mw) u.textSized(msg, rf(xx, y, xx + mw + 4, y + h), rs, false, colors::text);
            u.fill(rf(0, y, tw, y + h), band);
            u.textSized(tag, rf(0, y, tw, y + h), rs * 0.9f, true, ink, Align::Center);
            break;
        }
        case 3:     // Heure (et lieu)
        case 4: {   // Compte à rebours
            std::wstring big;
            if (cfg.tStyle == 3) {
                SYSTEMTIME st;
                GetLocalTime(&st);
                big = wfmt(L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
            } else {
                const int left = std::max(0, cfg.tCount - int(t));
                big = left >= 3600 ? wfmt(L"%d:%02d:%02d", left / 3600, left / 60 % 60, left % 60) : wfmt(L"%02d:%02d", left / 60, left % 60);
            }
            const std::wstring small = cfg.tStyle == 3 ? cfg.titleRole : cfg.titleName;
            const float bw = u.measureSized(big, ns, true) + 70;
            const float sw = small.empty() ? 0.f : u.measureSized(small, rs * 0.8f, false) + 50;
            const float w = std::max(bw, sw), h = hn + (small.empty() ? 0.f : rs * 1.6f);
            float x, y;
            place(w, h, x, y);
            if (!small.empty()) {
                u.fill(rf(x, y, x + w, y + rs * 1.6f), under);
                u.textSized(small, rf(x + 25, y, x + w - 10, y + rs * 1.6f), rs * 0.8f, false, colors::text);
            }
            const float by = y + (small.empty() ? 0.f : rs * 1.6f);
            u.fill(rf(x, by, x + w, by + hn), band);
            u.textSized(big, rf(x, by, x + w, by + hn), ns, true, ink, Align::Center);
            break;
        }
        case 5: {   // Générique : plein écran, texte centré
            u.fill(rf(0, 0, fw, fh), Color{0.03f, 0.035f, 0.05f, float(cfg.tBg) / 100.f});
            u.fill(rf(fw / 2 - 80, fh / 2 - ns * 1.3f, fw / 2 + 80, fh / 2 - ns * 1.3f + 8), band);
            u.textSized(cfg.titleName, rf(80, fh / 2 - ns * 1.1f, fw - 80, fh / 2 + ns * 0.5f), ns * 1.3f, true, colors::text, Align::Center);
            u.textSized(cfg.titleRole, rf(80, fh / 2 + ns * 0.6f, fw - 80, fh / 2 + ns * 0.6f + rs * 1.8f), rs, false, Color{0.8f, 0.82f, 0.86f, 1}, Align::Center);
            break;
        }
        default: {  // Lower third : bandeau couleur (nom) + bande sombre (fonction)
            const float wn = u.measureSized(cfg.titleName, ns, true), wr = cfg.titleRole.empty() ? 0.f : u.measureSized(cfg.titleRole, rs, false);
            const float w = std::min(fw - 240, std::max(wn, wr) + 80);
            float x, y;
            place(w, hn + hr, x, y);
            u.fill(rf(x, y, x + w, y + hn), band);
            u.textSized(cfg.titleName, rf(x + 40, y, x + w - 20, y + hn), ns, true, ink);
            if (hr > 0) {
                u.fill(rf(x, y + hn, x + w, y + hn + hr), under);
                u.textSized(cfg.titleRole, rf(x + 40, y + hn, x + w - 20, y + hn + hr), rs, false, colors::text);
            }
        }
        }
        u.end();
    };
    auto tDir = [&] {   // dossier des modèles de titres
        const std::wstring d = widen(knownFolder(FOLDERID_Documents)) + L"\\Zu\\Titres";
        SHCreateDirectoryExW(nullptr, d.c_str(), nullptr);
        return d;
    };
    auto titleKeys = [&](std::ostream& f) {
        f << "titre_style=" << cfg.tStyle << "\ntitre_couleur=" << cfg.tColor << "\ntitre_taille_nom=" << cfg.tNameSz << "\ntitre_taille_fonction=" << cfg.tRoleSz
          << "\ntitre_fond=" << cfg.tBg << "\ntitre_position=" << cfg.tPos << "\ntitre_animation=" << cfg.tAnim << "\ntitre_rebours=" << cfg.tCount
          << "\ntitre_duree=" << cfg.holdS << "\n";
        for (auto& t : cfg.titles) f << "titre=" << narrow(t.name) << "|" << narrow(t.role) << "\n";
    };
    // Lit un fichier texte UTF-8 (avec ou sans BOM), ligne par ligne.
    auto readLines = [](const std::wstring& path) {
        std::vector<std::wstring> out;
        std::ifstream f(path.c_str(), std::ios::binary);
        std::string l;
        bool first = true;
        while (std::getline(f, l)) {
            if (first && l.size() >= 3 && l.compare(0, 3, "\xEF\xBB\xBF") == 0) l.erase(0, 3);
            first = false;
            if (!l.empty() && l.back() == '\r') l.pop_back();
            out.push_back(widen(l));
        }
        return out;
    };
    auto importTitleModel = [&](const std::wstring& path) {
        std::vector<QuickTitle> rows;
        for (auto& l : readLines(path)) {
            const auto eq = l.find(L'=');
            if (eq == std::wstring::npos) continue;
            const std::wstring k = l.substr(0, eq), v = l.substr(eq + 1);
            const int iv = _wtoi(v.c_str());
            if (k == L"titre_style") cfg.tStyle = std::clamp(iv, 0, 5);
            else if (k == L"titre_couleur") cfg.tColor = std::clamp(iv, 0, 4);
            else if (k == L"titre_taille_nom") cfg.tNameSz = std::clamp(iv, 24, 160);
            else if (k == L"titre_taille_fonction") cfg.tRoleSz = std::clamp(iv, 16, 120);
            else if (k == L"titre_fond") cfg.tBg = std::clamp(iv, 0, 100);
            else if (k == L"titre_position") cfg.tPos = std::clamp(iv, 0, 2);
            else if (k == L"titre_animation") cfg.tAnim = std::clamp(iv, 0, 2);
            else if (k == L"titre_rebours") cfg.tCount = std::clamp(iv, 10, 36000);
            else if (k == L"titre_duree") cfg.holdS = std::clamp(iv, 0, 600);
            else if (k == L"titre") {
                const auto bar = v.find(L'|');
                rows.push_back({v.substr(0, bar), bar == std::wstring::npos ? L"" : v.substr(bar + 1)});
            }
        }
        if (!rows.empty()) { if (rows.size() > 7) rows.resize(7); cfg.titles = rows; }
        cfg.save();
        titleDirty = true;
    };
    // CSV : « nom ; fonction » (séparateur ; , ou tabulation), une ligne d'en-tête « nom » est ignorée.
    auto importCsv = [&](const std::wstring& path) {
        std::vector<QuickTitle> rows;
        for (auto& l : readLines(path)) {
            if (l.empty()) continue;
            size_t sep = l.find(L';');
            if (sep == std::wstring::npos) sep = l.find(L'\t');
            if (sep == std::wstring::npos) sep = l.find(L',');
            auto clean = [](std::wstring s) {
                while (!s.empty() && (s.front() == L' ' || s.front() == L'"')) s.erase(0, 1);
                while (!s.empty() && (s.back() == L' ' || s.back() == L'"')) s.pop_back();
                return s;
            };
            const std::wstring a = clean(l.substr(0, sep)), b = sep == std::wstring::npos ? L"" : clean(l.substr(sep + 1));
            std::wstring low = a;
            for (auto& ch : low) ch = wchar_t(towlower(ch));
            if (rows.empty() && (low == L"nom" || low == L"name")) continue;
            rows.push_back({a.substr(0, 60), b.substr(0, 60)});
            if (rows.size() == 7) break;
        }
        if (rows.empty()) { say(L"CSV vide ou illisible"); return; }
        cfg.titles = rows;
        cfg.save();
        say(std::to_wstring(rows.size()) + L" titres importés");
    };
    // ------------------------------------------------ écrans distants : MONITOR & TÉLÉCOMMANDE (maquettes 14 / 15)
    RemoteServer remote;
    auto newRemoteCodes = [&] {
        std::random_device rd;
        auto six = [&] { char b[8]; std::snprintf(b, sizeof b, "%06u", unsigned(rd() % 1000000)); return std::string(b); };
        std::string a = six(), o = six();
        while (o == a) o = six();
        remote.setCode(1, a);   // Assistant : Télécommande
        remote.setCode(3, o);   // Observateur : Monitor
    };
    newRemoteCodes();
    if (remote.start(7480)) std::printf("[écrans distants] page web sur TCP 7480\n");
    else std::printf("[écrans distants] port TCP 7480 indisponible\n");
    std::wstring remoteMsg, remoteMsgEdit;
    bool remoteMsgFocus = false;
    auto remoteStateAt = std::chrono::steady_clock::now();
    float remotePeak = -90;
    struct RemoteFeed {
        ComPtr<ID3D11Texture2D> small, stage;
        bool pending = false;
        std::chrono::steady_clock::time_point at;
    };
    std::map<std::string, RemoteFeed> remoteFeeds;
    std::set<std::string> remoteSeen;   // clients déjà annoncés dans le journal
    QrCode remoteQr = qrEncode("http://" + localIp() + ":7480/");
    // intercom : micro de la régie (bouton maintenu ou touche F9) -> écrans distants ; leurs voix -> casque de la régie
    Intercom intercom;
    intercom.onMic = [&](const int16_t* p, size_t k) { remote.pushTalk("regie", "Régie", p, k); };
    bool icMouse = false;
    std::set<std::string> icHeard;   // qui parlait à l'image précédente (journal)
    std::vector<std::string> icTalkers;
    const RECT kTalkBtn{1190, 1022, 1470, 1064};
    // ------------------------------------------------ plein écran : sorties PROGRAM / Multiview (2e écran ou celui-ci), régie en F11
    OutputWindow outPgm, outMv;
    ComPtr<ID3D11Texture2D> mvTex;
    Ui mvUi;
    bool fsMenu = false;
    std::wstring adjPath;          // média ouvert dans le panneau « Réglages » (mode Simple)
    bool adjConfirm = false, adjDrag = false;
    auto addTyped = [&](int kind) {   // 0 vidéo, 1 image, 2 musique
        static const wchar_t* const filt[3] = {
            L"Vidéos (MP4, MOV, MKV…)\0*.mp4;*.mov;*.mkv;*.ts;*.m4v;*.avi;*.wmv\0Tous les fichiers\0*.*\0",
            L"Images (PNG, JPG…)\0*.png;*.jpg;*.jpeg;*.bmp;*.gif\0Tous les fichiers\0*.*\0",
            L"Musique et sons (MP3, WAV, M4A…)\0*.mp3;*.wav;*.m4a;*.aac;*.wma;*.flac\0Tous les fichiers\0*.*\0"};
        static const wchar_t* const title[3] = {L"Ajouter une vidéo", L"Ajouter une image", L"Ajouter une musique"};
        const std::wstring f = pickFile(hwnd, filt[kind], title[kind]);
        if (f.empty()) return;
        if (!addMediaFile(gpu, reg, f)) { say(L"Fichier illisible"); return; }
        if (kind == 2) {   // une musique attend qu'on appuie sur Lecture
            std::lock_guard<std::mutex> lk(reg.mu);
            for (auto& c : reg.cams) if (c.path == f && c.video && c.video->audioOnly()) c.video->pause();
        }
        adjPath = f;
        adjConfirm = false;
        chromeDirty = true;
        say(L"Ajouté : " + upper(f.substr(f.find_last_of(L"\/") + 1)) + L" — réglages à droite");
    };
    auto openOutput = [&](OutputWindow& o, OutputWindow::Content c, bool here) {
        if (o.isOpen()) { o.close(); chromeDirty = true; return; }
        const auto mons = listMonitors();
        const int mine = monitorOfWindow(hwnd);
        int target = mine;
        if (!here) for (int i = 0; i < int(mons.size()); ++i) if (i != mine) { target = i; break; }
        if (!o.open(gpu, target, c, W, H)) { say(L"Sortie plein écran impossible"); return; }
        const std::wstring what = c == OutputWindow::Program ? L"PROGRAM" : L"Multiview";
        if (target == mine) say(what + L" en plein écran — Échap ou double-clic pour revenir");
        else { say(what + L" sur l'écran " + std::to_wstring(target + 1)); SetForegroundWindow(hwnd); }
        logEvent(L"Sortie plein écran : " + what + L" → écran " + std::to_wstring(target + 1));
        chromeDirty = true;
    };
    // menu « Plein écran » : position selon le mode (au-dessus de la barre d'insertion en Simple, sous le bouton en PRO)
    auto fsMenuRect = [&](int k) {
        const int x0 = cfg.pro ? 960 : 600, y0 = cfg.pro ? 578 : 512, x1 = cfg.pro ? 1518 : 1262;
        return RECT{x0 + 10, y0 + 12 + k * 56, x1 - 10, y0 + 12 + k * 56 + 50};
    };
    // ------------------------------------------------ scènes composées & éditeur de scène (maquette 04)
    bool viewDirty = true;           // éditeur / supervision : redessiner le décor à la prochaine image
    bool edView = false;
    int edCompo = 0, edSel = -1;
    bool edSnap = true, edSafe = false;
    std::vector<Compo> edUndo;       // états précédents de la scène éditée (Annuler)
    int edDrag = 0;                  // 0 rien, 1 déplacer, 2..9 poignées (coins puis côtés)
    int edX0 = 0, edY0 = 0;          // point de départ du glisser (pixels 1920×1080)
    CompoLayer edStart;
    int edGuideX = -1, edGuideY = -1;
    int edField = -1;                // champ en saisie : 0 X, 1 Y, 2 largeur, 3 hauteur, 4 opacité, 5..8 rognage H B G D
    std::wstring edBuf;
    bool edFresh = false;            // la première frappe remplace la valeur affichée
    auto edDelArm = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    int edAlign = 0;
    ComPtr<ID3D11Texture2D> compoScratch;
    std::map<std::string, ComPtr<ID3D11Texture2D>> compoTex;
    unsigned compoTick = 0;
    auto compoId = [](const Compo& c) { return "compo:" + narrow(c.name); };
    // Une source « scène composée » par scène du projet (ajoutées / retirées selon cfg.compos).
    auto syncCompos = [&]() {
        std::set<std::string> want, have;
        for (auto& c : cfg.compos) want.insert(compoId(c));
        {
            std::lock_guard<std::mutex> lk(reg.mu);
            for (size_t i = reg.cams.size(); i-- > 0;)
                if (reg.cams[i].compo && !want.count(reg.cams[i].id)) reg.cams.erase(reg.cams.begin() + std::ptrdiff_t(i));
            for (auto& c : reg.cams) if (c.compo) have.insert(c.id);
        }
        for (auto& c : cfg.compos)
            if (!have.count(compoId(c))) reg.addCompo(std::make_unique<CompoSource>(gpu, compoId(c)), c.name);
    };
    // Dispositions toutes faites (maquette 04, « Dispositions multicaméras »).
    auto compoPreset = [](int k, const std::vector<std::wstring>& s) {
        auto src = [&](size_t i) { return s.empty() ? std::wstring() : s[i % s.size()]; };
        auto L = [](const std::wstring& nm, int x, int y, int w, int h, int cl = 0, int cr = 0) {
            CompoLayer l;
            l.src = nm; l.x = x; l.y = y; l.w = w; l.h = h; l.cl = cl; l.cr = cr;
            return l;
        };
        std::vector<CompoLayer> v;
        switch (k) {
            case 0: v = {L(src(0), 0, 0, 1920, 1080), L(src(1), 1248, 688, 576, 324)}; break;                       // PiP
            case 1: v = {L(src(0), 0, 0, 958, 1080, 481, 481), L(src(1), 962, 0, 958, 1080, 481, 481)}; break;      // côte à côte
            case 2: v = {L(src(0), 0, 0, 1278, 1080, 321, 321), L(src(1), 1282, 0, 638, 538, 320, 320), L(src(2), 1282, 542, 638, 538, 320, 320)}; break;
            case 3: v = {L(src(0), 0, 0, 958, 538), L(src(1), 962, 0, 958, 538), L(src(2), 0, 542, 958, 538), L(src(3), 962, 542, 958, 538)}; break;
            case 4: v = {L(src(1), 64, 180, 1280, 720), L(src(0), 1380, 329, 480, 405, 320, 320)}; break;             // orateur + présentation
            default:
                for (int q = 0; q < 6; ++q) v.push_back(L(src(size_t(q)), (q % 3) * 642, (q / 3) * 542, 636, 538, 320, 320));
                break;
        }
        return v;
    };
    static const wchar_t* const kPresetNames[6] = {L"Picture-in-Picture", L"Côte à côte", L"Trois caméras", L"Quatre caméras", L"Orateur + présentation", L"Mosaïque"};
    // ------------------------------------------------ supervision & calibration (maquette 09)
    bool supView = false;
    std::string calCam;                       // caméra mesurée
    bool calRun = false;
    auto calT0 = std::chrono::steady_clock::now();
    std::vector<double> calVid, calAud;       // retards mesurés (ms) : flash vu dans l'image, bip entendu
    std::deque<std::pair<double, float>> calLum;   // (instant, luminance moyenne) des 3 dernières secondes
    bool calAbove = false, calAudAbove = false;
    int calFlashNo = -1;
    struct CalResult { double latMs = -1, avMs = -1; int flashes = 0, beeps = 0; };
    std::map<std::string, CalResult> calRes;
    ComPtr<ID3D11Texture2D> calTex, calStage[3];
    double calStageT[3] = {};
    int calRing = 0, calIssued = 0;
    std::vector<uint8_t> beepWav;             // bip 1 kHz, 120 ms (PlaySound depuis la mémoire)
    {
        const int rate = 44100, ns = rate * 12 / 100;
        auto put32 = [&](uint32_t v) { for (int k = 0; k < 4; ++k) beepWav.push_back(uint8_t(v >> (8 * k))); };
        auto put16 = [&](uint16_t v) { beepWav.push_back(uint8_t(v)); beepWav.push_back(uint8_t(v >> 8)); };
        for (char ch : std::string("RIFF")) beepWav.push_back(uint8_t(ch));
        put32(uint32_t(36 + ns * 2));
        for (char ch : std::string("WAVEfmt ")) beepWav.push_back(uint8_t(ch));
        put32(16); put16(1); put16(1); put32(uint32_t(rate)); put32(uint32_t(rate * 2)); put16(2); put16(16);
        for (char ch : std::string("data")) beepWav.push_back(uint8_t(ch));
        put32(uint32_t(ns * 2));
        for (int i = 0; i < ns; ++i) put16(uint16_t(int16_t(std::sin(2 * 3.14159265 * 1000 * i / rate) * 20000)));
    }
    auto median = [](std::vector<double> v) {
        if (v.empty()) return -1.0;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    auto parseLost = [](const std::string& t) {
        const auto p = t.find("perdus ");
        return p == std::string::npos ? -1 : std::atoi(t.c_str() + p + 7);
    };
    // Ouvre l'éditeur sur la scène composée de la source « at », ou en crée une (disposition PiP des caméras).
    auto openEditor = [&](const std::vector<Camera>& cs, int at) {
        int k = -1;
        if (at >= 0 && at < int(cs.size()) && cs[size_t(at)].compo)
            for (size_t q = 0; q < cfg.compos.size(); ++q) if (compoId(cfg.compos[q]) == cs[size_t(at)].id) k = int(q);
        if (k < 0) {
            std::vector<std::wstring> names;
            for (auto& c : cs) if (!c.media && c.main) names.push_back(c.name);
            if (at >= 0 && at < int(cs.size()) && !cs[size_t(at)].compo && !cs[size_t(at)].replay) {
                names.erase(std::remove(names.begin(), names.end(), cs[size_t(at)].name), names.end());
                names.insert(names.begin(), cs[size_t(at)].name);
            }
            auto taken = [&](const std::wstring& nm) {
                for (auto& x : cfg.compos) if (x.name == nm) return true;
                for (auto& x : cs) if (x.name == nm) return true;
                return false;
            };
            int num = 1;
            while (taken(L"COMPO " + std::to_wstring(num))) ++num;
            Compo c;
            c.name = L"COMPO " + std::to_wstring(num);
            c.layers = compoPreset(0, names);
            cfg.compos.push_back(c);
            cfg.scenes.push_back({c.name, c.name, false});
            cfg.save();
            syncCompos();
            k = int(cfg.compos.size()) - 1;
            logEvent(L"Scène composée créée : " + c.name);
        }
        edCompo = k;
        edSel = -1;
        edUndo.clear();
        edField = -1;
        edView = true;
        chromeDirty = true;
    };
    // ------------------------------------------------ réglages, appareils & rôles (maquette 13)
    bool setView = false;
    int setSec = 0;                   // rubrique choisie à gauche
    std::atomic<int> fwState{-1};     // pare-feu : -1 inconnu / en cours, 0 aucune règle, 1 règle Zu présente
    std::thread fwThread;
    std::vector<std::wstring> logLines;
    auto logAt = std::chrono::steady_clock::now() - std::chrono::hours(1);
    auto checkFirewall = [&] {
        if (fwThread.joinable()) { if (fwState < 0) return; fwThread.join(); }
        fwState = -1;
        fwThread = std::thread([&fwState] {
            const std::string out = runHidden(L"netsh advfirewall firewall show rule name=all dir=in");
            fwState = out.find("7401") != std::string::npos ? 1 : 0;
        });
    };
    // ------------------------------------------------ instant replay (maquette 11)
    bool repView = false;
    ReplayPlayer* player = nullptr;
    std::string repCam;               // caméra relue (id)
    double repIn = 0, repOut = 0;     // extrait : heures Source::replayClock()
    int repBack = 0;                  // dernier bouton « -N s » utilisé
    float repSpeed = 1.f;
    bool repBadge = true, repAuto = true;   // habillage REPLAY + transition ; retour au direct à la fin
    std::string repReturnId;          // caméra à reprendre après le replay
    auto repAirAt = std::chrono::steady_clock::now();
    std::map<std::string, std::vector<double>> repMarks;   // repères (touche M) par caméra
    struct ReplayClip { std::wstring name, camName; std::vector<Source::ReplayAu> aus; double in = 0, out = 0; std::wstring file; };
    std::vector<ReplayClip> clips;
    int selClip = -1;                 // extrait chargé depuis un clip enregistré (sinon : tampon de la caméra)
    int repDrag = 0;                  // 1 : point d'entrée, 2 : point de sortie (glisser sur la frise)
    float repA = 0;                   // opacité de l'habillage REPLAY à l'antenne
    auto replayIndex = [&](const std::vector<Camera>& cs) {
        for (int i = 0; i < int(cs.size()); ++i) if (cs[size_t(i)].replay) return i;
        return -1;
    };
    auto repRange = [&](double& a, double& b) {   // frise : 30 dernières secondes, ou la durée du clip chargé
        if (selClip >= 0 && selClip < int(clips.size()) && !clips[size_t(selClip)].aus.empty()) {
            a = clips[size_t(selClip)].aus.front().t;
            b = clips[size_t(selClip)].aus.back().t;
        } else {
            b = Source::replayClock();
            a = b - Source::kReplaySeconds;
        }
    };
    auto ensurePlayer = [&] {
        {
            std::lock_guard<std::mutex> lk(reg.mu);
            for (auto& c : reg.cams) if (c.replay) return;
        }
        auto p = std::make_unique<ReplayPlayer>(gpu);
        p->speed = repSpeed;
        player = p.get();
        reg.addReplay(std::move(p));
    };
    // Charge l'extrait [in, out] de la caméra (ou du clip choisi) dans le lecteur.
    auto loadReplay = [&](const std::vector<Camera>& cs) {
        ensurePlayer();
        if (selClip >= 0 && selClip < int(clips.size())) {
            const ReplayClip& c = clips[size_t(selClip)];
            repIn = std::clamp(repIn, c.in, c.out);
            repOut = std::clamp(repOut, repIn + 0.2, c.out);
            player->load(c.aus, repIn, repOut);
            return true;
        }
        const int i = indexById(cs, repCam);
        if (i < 0 || !cs[size_t(i)].main) return false;
        auto aus = cs[size_t(i)].main->replayCopy(repIn, repOut);
        if (aus.empty()) return false;
        player->load(std::move(aus), repIn, repOut);
        return true;
    };
    auto firstCamera = [](const std::vector<Camera>& cs) {
        for (int i = 0; i < int(cs.size()); ++i) if (!cs[size_t(i)].media && cs[size_t(i)].main) return i;
        return -1;
    };
    // « -N s » : les N dernières secondes de la caméra choisie (par défaut celle à l'antenne).
    auto quickReplay = [&](const std::vector<Camera>& cs, int sec, int pgmNow) {
        selClip = -1;
        if (indexById(cs, repCam) < 0) {
            const int p = pgmNow >= 0 && pgmNow < int(cs.size()) && !cs[size_t(pgmNow)].media ? pgmNow : firstCamera(cs);
            if (p < 0) { say(L"Aucune caméra connectée : rien à rejouer"); return; }
            repCam = cs[size_t(p)].id;
        }
        const double now = Source::replayClock();
        repOut = now;
        repIn = now - sec;
        repBack = sec;
        if (!loadReplay(cs)) say(L"Tampon vide pour cette caméra");
    };
    auto airReplay = [&](const std::vector<Camera>& cs, int pgmNow) {
        const int ri = replayIndex(cs);
        if (ri < 0 || !player || !player->loaded()) { say(L"Choisissez d'abord un extrait (-5 s, -10 s…)"); return; }
        if (pgmNow == ri) return;
        if (pgmNow >= 0 && pgmNow < int(cs.size())) repReturnId = cs[size_t(pgmNow)].id;
        player->loop = false;
        player->paused = false;
        player->restart();
        repAirAt = std::chrono::steady_clock::now();
        startTransition(ri, repBadge ? cfg.trans : kCut, cfg.autoMs);
        std::printf("[replay] à l'antenne : %.1f s à %.0f %%\n", repOut - repIn, repSpeed * 100);
    };
    auto backToLive = [&](const std::vector<Camera>& cs) {
        int i = indexById(cs, repReturnId);
        if (i < 0 || cs[size_t(i)].replay) i = firstCamera(cs);
        if (i < 0) i = 0;
        if (player) player->loop = true;
        startTransition(i, repBadge ? cfg.trans : kCut, cfg.autoMs);
        std::printf("[replay] retour au direct\n");
    };
    auto markNow = [&](const std::vector<Camera>& cs, int pgmNow) {
        int i = pgmNow >= 0 && pgmNow < int(cs.size()) && !cs[size_t(pgmNow)].media ? pgmNow : indexById(cs, repCam);
        if (i < 0) i = firstCamera(cs);
        if (i < 0) return;
        repMarks[cs[size_t(i)].id].push_back(Source::replayClock());
        say(L"Repère posé sur " + cs[size_t(i)].name);
    };
    auto replayDir = [&] {
        const std::wstring d = widen(knownFolder(FOLDERID_Documents)) + L"\\Zu\\Replays\\" + cfg.project;
        SHCreateDirectoryExW(nullptr, d.c_str(), nullptr);
        return d;
    };
    // « Sauver le clip » : copie sans réencodage (fichier .ts) et ajout à la bibliothèque Médias.
    auto saveClip = [&](const std::vector<Camera>& cs) {
        if (!player || !player->loaded()) { say(L"Aucun extrait à sauver"); return; }
        ReplayClip c;
        c.in = repIn;
        c.out = repOut;
        if (selClip >= 0 && selClip < int(clips.size())) {
            c.aus = clips[size_t(selClip)].aus;
            c.camName = clips[size_t(selClip)].camName;
        } else {
            const int i = indexById(cs, repCam);
            if (i < 0 || !cs[size_t(i)].main) return;
            c.aus = cs[size_t(i)].main->replayCopy(repIn, repOut);
            c.camName = cs[size_t(i)].name;
        }
        if (c.aus.empty()) { say(L"Tampon vide"); return; }
        c.name = L"Replay " + std::to_wstring(clips.size() + 1);
        SYSTEMTIME st;
        GetLocalTime(&st);
        c.file = replayDir() + L"\\" + cfg.project + wfmt(L"_%02u%02u%02u_", st.wHour, st.wMinute, st.wSecond) + c.camName + L".ts";
        {
            std::ofstream f(c.file.c_str(), std::ios::binary);
            TsMuxer mux([&](const uint8_t* d, size_t n) { f.write(reinterpret_cast<const char*>(d), std::streamsize(n)); });
            const int64_t p0 = c.aus.front().pts;
            for (auto& a : c.aus)
                if (a.t <= c.out) mux.writeVideo(a.data->data(), a.data->size(), a.pts - p0 + 90000, a.key);
        }
        std::printf("[replay] clip %s : %zu images -> %s\n", narrow(c.name).c_str(), c.aus.size(), narrow(c.file).c_str());
        const bool added = addMediaFile(gpu, reg, c.file);
        clips.push_back(std::move(c));
        say(added ? L"Clip enregistré et ajouté aux Médias" : L"Clip enregistré dans Documents\\Zu\\Replays");
    };
    // ------------------------------------------------ macros & raccourcis (maquette 12)
    bool macView = false;
    int selMac = 0;                  // macro choisie dans l'éditeur
    int macRun = -1;                 // macro en cours d'exécution
    size_t macStep = 0;
    auto macWait = std::chrono::steady_clock::now();
    bool macWaitMedia = false;
    struct AudioFade { std::string id; float from, to; std::chrono::steady_clock::time_point t0; float dur; };
    std::vector<AudioFade> fades;
    static const wchar_t* kStepNames[10] = {L"CUT", L"AUTO", L"MÉDIA", L"AUDIO", L"LOGO", L"TITRE", L"REC", L"DIRECT", L"ATTENTE", L"NOIR"};
    static const Color kStepColors[10] = {{0.55f, 0.7f, 1, 1}, {0.55f, 0.7f, 1, 1}, {0.45f, 0.9f, 0.6f, 1}, {0.95f, 0.75f, 0.3f, 1}, {0.8f, 0.6f, 1, 1},
                                          {0.8f, 0.6f, 1, 1}, {1, 0.45f, 0.45f, 1}, {1, 0.45f, 0.45f, 1}, {0.75f, 0.77f, 0.8f, 1}, {0.75f, 0.77f, 0.8f, 1}};
    auto keyName = [](int k) { return k ? L"F" + std::to_wstring(k) : std::wstring(L"—"); };
    auto stepText = [&](const MacroStep& s) -> std::wstring {
        const std::wstring a = s.arg.empty() ? std::wstring() : L"« " + s.arg + L" »";
        switch (s.type) {
        case 0: return L"CUT vers " + (a.empty() ? L"la première caméra" : a);
        case 1: return L"AUTO (transition du projet) vers " + (a.empty() ? L"la première caméra" : a);
        case 2: return a.empty() ? L"Lancer le média à l'antenne (depuis le début)" : L"Lancer " + a + L" depuis le début";
        case 3: return (s.arg.empty() ? std::wstring(L"PROGRAM") : s.arg) + (s.val <= -60 ? L" → coupé" : L" → " + wfmt(L"%+.0f dB", s.val));
        case 4: return s.val > 0 ? L"Afficher le logo" : L"Masquer le logo";
        case 5: return s.val > 0 ? (a.empty() ? L"Afficher le titre en cours" : L"Afficher le titre " + a) : L"Retirer le titre";
        case 6: return s.val > 0 ? L"Démarrer l'enregistrement (PGM + ISO)" : L"Arrêter l'enregistrement";
        case 7: return s.val > 0 ? L"Démarrer le direct (destinations cochées)" : L"Arrêter le direct";
        case 8: return s.val < 0 ? L"Attendre la fin du média à l'antenne" : L"Attendre";
        default: return s.val > 0 ? L"Fondu au noir" : L"Sortir du noir";
        }
    };
    auto stepValue = [&](const MacroStep& s) -> std::wstring {
        if (s.type == 3) return s.dur > 0 ? wfmt(L"en %.0f s", s.dur) : L"immédiat";
        if (s.type == 8) return s.val < 0 ? L"fin du média" : wfmt(L"%.0f s", s.val);
        if (s.type == 1) return wfmt(L"%.1f s", cfg.autoMs / 1000.0);
        return L"immédiat";
    };
    auto macDuration = [&](const MacroDef& m) {
        double t = 0;
        for (auto& s : m.steps) {
            if (s.type == 8 && s.val > 0) t += s.val;
            else if (s.type == 1) t += cfg.autoMs / 1000.0;
        }
        return t;
    };
    auto runMacro = [&](int m) {
        if (cfg.macros.empty()) cfg.defaultMacros();
        if (m < 0 || m >= int(cfg.macros.size())) return;
        macRun = m;
        macStep = 0;
        macWait = std::chrono::steady_clock::now();
        macWaitMedia = false;
        say(L"Macro " + cfg.macros[size_t(m)].name);
        std::printf("[macro] %s\n", narrow(cfg.macros[size_t(m)].name).c_str());
    };
    auto stopMacro = [&] {
        if (macRun < 0) return;
        say(L"Macro " + cfg.macros[size_t(macRun)].name + L" arrêtée");
        macRun = -1;
        fades.clear();
    };



    auto autoPvw = [&] { startTransition(pvw, cfg.trans, cfg.autoMs); };
    auto cut = [&] {   // Pro : échange PREVIEW et PROGRAM
        if (tr.active()) return;
        std::swap(pgm, pvw);
        if (pendingTitle >= 0) { setTitle(pendingTitle == 1); pendingTitle = -1; }
    };
    // Nom automatique : {projet}_{AAAAMMJJ-HHMMSS}, puis _PGM.ts ou _ISO-CAMx.ts
    std::string isoBase;
    auto recName = [&] {
        std::string p;
        for (wchar_t c : cfg.project) p += iswalnum(c) ? narrow(std::wstring(1, c)) : (c == L' ' || c == L'-' || c == L'_') ? "-" : "";
        if (p.empty()) p = "Zu";
        SYSTEMTIME st;
        GetLocalTime(&st);
        char b[32];
        std::snprintf(b, sizeof b, "_%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return p + b;
    };
    auto stopIsos = [&] {
        std::lock_guard<std::mutex> lk(reg.mu);
        for (auto& s : reg.owned) s->stopIso();
        isoBase.clear();
    };
    auto ensureIsos = [&] {   // chaque caméra connectée a son fichier ISO pendant l'enregistrement
        if (isoBase.empty()) return;
        std::lock_guard<std::mutex> lk(reg.mu);
        for (auto& c : reg.cams)
            if (!c.media && c.main && c.main->isConnected() && !c.main->isoOn()) c.main->startIso(widen(isoBase + "_ISO-" + narrow(c.name) + ".ts"));
    };
    auto toggleRec = [&] {
        if (rec.active()) { rec.stop(); stopIsos(); return; }
        const std::string name = recName();
        if (!rec.start(gpu, opt, opt.outDir, name)) { say(L"Enregistrement impossible"); return; }
        writeSession(sessionFile, cfg, rec.path, cfg.maxCams);
        if (cfg.iso) { isoBase = opt.outDir + "\\" + name; ensureIsos(); }
    };
    // ------------------------------------------------ diffusion en direct (maquette 08)
    std::vector<std::unique_ptr<LiveDestination>> live;   // même ordre que cfg.dests
    std::vector<LiveStatus> liveSt;
    std::vector<std::vector<float>> liveHist;             // débit des 12 dernières secondes
    auto liveStarted = std::chrono::steady_clock::now();
    auto liveCount = [&] { int k = 0; for (auto& l : live) k += l ? 1 : 0; return k; };
    auto ensureDests = [&] {
        if (cfg.dests.empty()) {
            cfg.dests.push_back(Dest{L"YouTube", "rtmp://a.rtmp.youtube.com/live2", "", true});
            cfg.dests.push_back(Dest{L"Facebook", "rtmps://live-api-s.facebook.com:443/rtmp/", "", true});
            cfg.dests.push_back(Dest{L"Serveur privé", "srt://", "", false});
        }
        live.resize(std::max(live.size(), cfg.dests.size()));
        liveSt.resize(live.size());
        liveHist.resize(live.size());
    };
    auto startDest = [&](size_t i) -> bool {
        ensureDests();
        if (i >= cfg.dests.size() || live[i]) return false;
        const Dest& d = cfg.dests[i];
        const bool srt = d.url.rfind("srt://", 0) == 0;
        if (d.url.size() < 9) { say(d.name + L" : indiquez l'adresse du serveur"); return false; }
        if (!srt && d.key.empty()) { say(d.name + L" : collez la clé de diffusion (Ctrl+V)"); return false; }
        if (!rec.ensureEncoder(gpu, opt)) { say(L"Compression H.264 impossible"); return false; }
        if (!liveCount()) liveStarted = std::chrono::steady_clock::now();
        live[i] = std::make_unique<LiveDestination>(d.url, d.key);
        live[i]->start();
        liveHist[i].clear();
        {
            std::lock_guard<std::mutex> lk(rec.muxMu);
            rec.outs.push_back(live[i].get());
        }
        std::printf("[direct] départ vers %s (%s)\n", narrow(d.name).c_str(), d.url.c_str());
        return true;
    };
    auto stopDest = [&](size_t i) {
        if (i >= live.size() || !live[i]) return;
        {
            std::lock_guard<std::mutex> lk(rec.muxMu);
            rec.outs.erase(std::remove(rec.outs.begin(), rec.outs.end(), live[i].get()), rec.outs.end());
        }
        live[i]->stop();
        live[i].reset();
        liveSt[i] = LiveStatus{};
        rec.stopEncoderIfIdle();
    };
    auto startLive = [&] {
        ensureDests();
        int k = 0;
        for (size_t i = 0; i < cfg.dests.size(); ++i) if (cfg.dests[i].on && !live[i] && startDest(i)) ++k;
        if (k) say(L"Direct lancé vers " + std::to_wstring(k) + (k > 1 ? L" destinations" : L" destination"));
    };
    auto stopLive = [&] {
        for (size_t i = 0; i < live.size(); ++i) stopDest(i);
        say(L"Direct arrêté");
    };
    std::vector<HistItem> history;
    std::wstring recoveredRec = lastSession.recPath;   // fichier d'une production interrompue
    uint64_t diskFree = 0, diskTotal = 0;
    auto scanHistory = [&] {
        history.clear();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(widen(opt.outDir + "\\*.ts").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                HistItem it;
                it.name = fd.cFileName;
                it.path = widen(opt.outDir) + L"\\" + fd.cFileName;
                it.size = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                it.when = fd.ftLastWriteTime;
                history.push_back(it);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        std::sort(history.begin(), history.end(), [](const HistItem& a, const HistItem& b) { return CompareFileTime(&a.when, &b.when) > 0; });
        ULARGE_INTEGER fr{}, tot{};
        if (GetDiskFreeSpaceExW(widen(opt.outDir).c_str(), &fr, &tot, nullptr)) { diskFree = fr.QuadPart; diskTotal = tot.QuadPart; }
    };

    auto addMediaDialog = [&] {
        const std::wstring f = pickFile(hwnd, L"Médias (vidéos, sons, images)\0*.mp4;*.mov;*.mkv;*.ts;*.m4v;*.avi;*.wmv;*.mp3;*.wav;*.m4a;*.aac;*.wma;*.flac;*.png;*.jpg;*.jpeg;*.bmp;*.gif\0Tous les fichiers\0*.*\0",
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

    using namespace ui_colors;
    // --- aides de dessin (décor : ui)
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

    // ------------------------------------------------ projets et accueil
    bool home = true, showAll = false;
    bool srcView = false;                 // écran Sources affiché (le PROGRAM et l'enregistrement continuent)
    bool outView = false;                 // écran Sorties (diffusion en direct, enregistrement)
    std::string srcSel, pendShownKey, selLoadedFor;
    std::wstring pendLabel, selLabel, qrFor;
    QrCode qr;
    const void* lostFrame = nullptr;     // caméra à l'antenne : dernière image vue et depuis quand
    int lostPgm = -1;
    auto lostAt = std::chrono::steady_clock::now();
    std::vector<ProjectInfo> projects = listProjects(projDir);
    std::map<std::string, Picture> thumbs;   // vignettes chargées, par chemin de projet
    auto loadThumbs = [&] {
        for (auto& p : projects) {
            if (thumbs.count(p.path) || GetFileAttributesW(p.thumb.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            Picture pic;
            if (loadPicture(gpu, p.thumb, pic)) thumbs[p.path] = pic;
        }
    };
    loadThumbs();
    auto uniqueName = [&](const std::wstring& base) {
        for (int i = 1;; ++i) {
            const std::wstring nm = base + (i > 1 ? L" " + std::to_wstring(i) : L"");
            if (std::none_of(projects.begin(), projects.end(), [&](const ProjectInfo& p) { return p.name == nm; })) return nm;
        }
    };
    auto openProject = [&](const std::string& path) {
        cfg = Settings{};
        cfg.load(path);
        for (auto& m : mixer.inputs) { m->s = ChannelSettings{}; if (!m->camera) m->s.mute = true; if (m->id == "PC") m->s.toCasque = false; }
        mixer.pgm = ChannelSettings{};
        mixer.casque = ChannelSettings{};
        mixer.load(cfg.mixLines);
        mixer.dropouts = 0;
        {   // médias du projet (ceux déjà ouverts restent)
            std::set<std::wstring> have;
            { std::lock_guard<std::mutex> lk(reg.mu); for (auto& c : reg.cams) if (c.media) have.insert(c.path); }
            for (auto& m : cfg.media) if (!have.count(m) && GetFileAttributesW(m.c_str()) != INVALID_FILE_ATTRIBUTES && !addMediaFile(gpu, reg, m)) std::printf("[projet] média illisible : %s\n", narrow(m).c_str());
        }
        syncCompos();
        cfg.opened = nowStamp();
        cfg.save();
        logo = Picture{};
        if (!cfg.logoPath.empty() && !loadPicture(gpu, cfg.logoPath, logo)) cfg.logoPath.clear();
        logoOn = cfg.logoOnStart;
        titleOn = ftb = false;
        logoA = titleA = ftbA = 0;
        titleDirty = badgeDirty = chromeDirty = true;
        focus = 0;
        tab = 0;
        tr = Transition{};
        pendingTitle = -1;
        writeSession(sessionFile, cfg, "", cfg.maxCams);
        lastSession.found = false;
        home = false;
        std::printf("[projet] ouverture : %s\n", path.c_str());
    };
    auto createProject = [&](const std::wstring& name, const Template* t) {
        Settings s;
        s.project = name;
        if (t) {
            s.scenes = t->scenes;
            s.titles = t->titles;
            s.trans = t->trans;
            s.afv = t->afv;
            if (!t->afv) s.audioFixed = L"CAM1";
            s.logoOnStart = t->logo;
            s.pro = t->pro;
            if (!t->titles.empty()) { s.titleName = t->titles[0].name; s.titleRole = t->titles[0].role; }
        } else {
            s.titles.push_back({s.titleName, s.titleRole});
        }
        s.path = newProjectPath(projDir, name);
        s.save();
        openProject(s.path);
    };
    auto saveThumb = [&] {   // image PROGRAM réduite : vignette du projet à l'accueil
        if (cfg.path.empty() || !thumbTex) return;
        comp.clear(thumbTex.Get());
        quad.draw(comp.program(), thumbTex.Get(), RECT{0, 0, 480, 270}, 1.f);
        if (!savePicture(gpu, thumbTex.Get(), widen(cfg.path.substr(0, cfg.path.size() - 4) + ".png")))
            std::printf("[projet] vignette impossible\n");
        thumbs.erase(cfg.path);
    };
    auto goHome = [&] {
        if (rec.active()) { say(L"Arrêtez l'enregistrement avant de revenir à l'accueil"); return; }
        saveThumb();
        cfg.save();
        DeleteFileW(widen(sessionFile).c_str());
        cfg = Settings{};
        home = true;
        chromeDirty = true;
        projects = listProjects(projDir);
        loadThumbs();
    };

    int sessionTick = 0;
    int pushTick = 0;
    // Nom dans la production et réglages vidéo envoyés au téléphone (il ne redémarre que si quelque chose change).
    auto pushDevice = [&](const Camera& c, const Device& d) {
        if (!c.main) return;
        c.main->sendControl("ZU NAME " + narrow(d.label));
        if (d.height > 0)
            c.main->sendControl("ZU CONF h=" + std::to_string(d.height) + " fps=" + std::to_string(d.fps > 0 ? d.fps : 30) +
                                " br=" + std::to_string(d.kbps > 0 ? d.kbps : 8000));
    };
    // --- chaque seconde : statistiques, tally répété (une caméra qui se reconnecte retrouve son état)
    auto perSecond = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextStats) {
            nextStats = now + std::chrono::seconds(1);
            cpu = cpuPercent();
            for (size_t i = 0; i < live.size(); ++i) {   // diffusion : état et débit de chaque destination
                if (!live[i]) continue;
                const auto prev = liveSt[i].state;
                liveSt[i] = live[i]->status();
                liveHist[i].push_back(float(liveSt[i].mbps));
                if (liveHist[i].size() > 12) liveHist[i].erase(liveHist[i].begin());
                if (prev != liveSt[i].state && i < cfg.dests.size()) {
                    if (liveSt[i].state == LiveStatus::Live) say(cfg.dests[i].name + L" : en direct");
                    else if (prev == LiveStatus::Live) say(cfg.dests[i].name + L" : coupée, reconnexion automatique");
                }
            }
            ensureIsos();
            if (!cfg.path.empty()) cfg.mixLines = mixer.save();
            if (!cfg.path.empty()) {
                std::lock_guard<std::mutex> lk(reg.mu);
                cfg.media.clear();
                for (auto& c : reg.cams) if (c.media && !c.path.empty()) cfg.media.push_back(c.path);
            }
            if (mixer.encode) {   // dérive entre l'horloge du son (PC) et le compteur d'images : on recale au-delà de 100 ms
                const int64_t expect = rec.frames * 90000 / kFps, got = mixer.encodedSamples() * 90000 / kMixRate + rec.audioOffset;
                if (std::llabs(expect - got) > 9000) rec.audioOffset += expect - got;
            }
            if (++stageFrames % 5 == 0) {
                std::printf("[profil] ms/image : program %.1f · audio %.1f · décor %.1f ms × %d · vidéos+étiquettes %.1f · affichage %.1f · retards %lld\n",
                            stageMs[4] / 150, stageMs[5] / 150, chromeCount ? stageMs[6] / chromeCount : 0.0, chromeCount, stageMs[8] / 150, stageMs[7] / 150, static_cast<long long>(lateFrames));
                chromeCount = 0;
                std::fill(std::begin(stageMs), std::end(stageMs), 0.0);
            }
            const double t = std::chrono::duration<double>(now - t0).count();
            sendTally();
            {   // appairage : code renouvelé toutes les 5 min, demandes en attente, messages pour la barre d'état
                std::lock_guard<std::mutex> lk(pairing.mu);
                if (now - pairing.codeAt > std::chrono::minutes(5)) { pairing.newCode(); chromeDirty = true; }
                for (auto it = pairing.pending.begin(); it != pairing.pending.end();) {
                    bool alive = false;
                    for (auto& s : it->srcs)
                        if (s->isConnected()) { alive = true; s->sendControl("ZU WAIT"); }
                    if (!alive && now - it->since > std::chrono::seconds(5)) {   // le téléphone a abandonné
                        for (auto& s : it->srcs) { s->stop(); pairing.parked.push_back(std::move(s)); }
                        it = pairing.pending.erase(it);
                        chromeDirty = true;
                    } else ++it;
                }
                for (auto it = pairing.refusing.begin(); it != pairing.refusing.end();) {
                    if (now - it->second < std::chrono::seconds(6) && it->first->isConnected()) { it->first->sendControl("ZU REFUSE"); ++it; continue; }
                    it->first->stop();
                    pairing.parked.push_back(std::move(it->first));
                    it = pairing.refusing.erase(it);
                }
                if (!pairing.notice.empty()) { say(pairing.notice); pairing.notice.clear(); chromeDirty = true; }
            }
            const bool pushNow = ++pushTick % 5 == 0;   // réglages répétés : un téléphone qui se reconnecte les retrouve
            std::lock_guard<std::mutex> lk(reg.mu);
            for (auto& c : reg.cams) {
                if (pushNow && !c.media && c.main) {
                    std::lock_guard<std::mutex> lk2(pairing.mu);
                    if (const Device* d = pairing.find(c.key)) pushDevice(c, *d);
                }
                if (c.main) { c.stats = c.main->snapshot(); c.rttMs = parseRtt(c.stats.transport); }
                if (c.proxy) c.proxyStats = c.proxy->snapshot();
                if (!c.media && c.main) {   // Supervision : retard à l'arrivée, 10 dernières minutes
                    auto& h = lagHist[c.id];
                    h.push_back(c.stats.connected ? float(std::max(0.0, c.stats.arrivalLagMs)) : -1.f);
                    if (h.size() > 600) h.pop_front();
                }
                if (csv.is_open() && !c.media)
                    csv << t << ",\"" << c.id << "\"," << c.stats.decodeFps << ',' << c.stats.inputMbps << ',' << c.stats.ccErrors << ','
                        << c.rttMs << ',' << c.stats.arrivalLagMs << ',' << (rec.active() ? 1 : 0) << '\n';
            }
            if (!home) {
                int cn = 0;
                for (auto& c : reg.cams) cn += !c.media;
                if (cn > cfg.maxCams) { cfg.maxCams = cn; cfg.save(); }
                if (++sessionTick % 30 == 0) writeSession(sessionFile, cfg, rec.active() ? rec.path : "", cfg.maxCams);   // signe de vie
            }
            if (csv.is_open()) csv.flush();
        }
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
        // --- scènes composées (maquette 04) : couches rendues dans une surface BGRA, publiée comme l'image de la source
        ++compoTick;
        for (int i = 0; i < n; ++i) {
            if (!cams[size_t(i)].compo) continue;
            const Compo* cp = nullptr;
            for (auto& c : cfg.compos) if (compoId(c) == cams[size_t(i)].id) cp = &c;
            if (!cp) continue;
            const bool edited = edView && edCompo >= 0 && edCompo < int(cfg.compos.size()) && &cfg.compos[size_t(edCompo)] == cp;
            const bool needed = i == pgm || i == pvw || (tr.active() && (i == tr.from || i == tr.to)) || edited || pgmFrames[size_t(i)] == nullptr;
            if (!needed && compoTick % 6 != unsigned(i % 6)) continue;   // vignettes : 5 images/s suffisent
            auto& tex = compoTex[cams[size_t(i)].id];
            if (!tex) tex = comp.createBgra();
            if (!compoScratch) compoScratch = comp.createBgra();
            if (!tex || !compoScratch) continue;
            const float* bg = kCompoBg[std::clamp(cp->bg, 0, kCompoBgCount - 1)];
            comp.clear(tex.Get(), bg[0], bg[1], bg[2]);
            for (auto& l : cp->layers) {
                if (!l.vis || l.w < 2 || l.h < 2 || l.op <= 0) continue;
                const int si = indexByName(l.src);
                if (si < 0 || cams[size_t(si)].compo || !pgmFrames[size_t(si)]) continue;
                comp.clear(compoScratch.Get());
                comp.blit(*pgmFrames[size_t(si)], compoScratch.Get(), RECT{0, 0, W, H});
                quad.draw(compoScratch.Get(), tex.Get(), RECT{l.x, l.y, l.x + l.w, l.y + l.h}, float(l.op) / 100.f,
                          float(l.cl) / float(W), float(l.ct) / float(H), 1.f - float(l.cr) / float(W), 1.f - float(l.cb) / float(H));
            }
            auto f = std::make_shared<DecodedFrame>();
            f->texture = tex;
            f->width = W;
            f->height = H;
            f->rgb = true;
            pgmFrames[size_t(i)] = tileFrames[size_t(i)] = f;
            static_cast<CompoSource*>(cams[size_t(i)].main)->push(f);
        }
        // --- écrans distants (maquettes 14 / 15) : commandes reçues, vérifiées selon le rôle et la matrice des permissions
        for (auto& c : remote.takeCommands()) {
            if (c.role < 0 || c.role >= kRoleCount) continue;
            // rangées de kPermNames : 1 commuter, 2 titres, 3 médias, 4 audio, 5 REC, 6 direct ; REC et direct demandent « Oui »
            auto allowed = [&](int row) { return prefs.perm[row][c.role] >= (row == 5 || row == 6 ? 2 : 1); };
            const std::wstring arg = widen(c.arg);
            bool ok = true;
            if (c.action == "source") {
                const int i = indexByName(arg);
                const bool med = i >= 0 && cams[size_t(i)].media && !cams[size_t(i)].compo;
                if (i < 0 || !allowed(med ? 3 : 1)) ok = false;
                else if (cfg.pro) pvw = i;
                else if (i != pgm && !tr.active()) startTransition(i, cfg.trans, cfg.autoMs);
            } else if (c.action == "cut" || c.action == "auto") {
                if (!allowed(1) || !cfg.pro || tr.active()) ok = false;
                else if (c.action == "cut") cut();
                else autoPvw();
            } else if (c.action == "titre") {
                const size_t k = size_t(std::atoi(c.arg.c_str()));
                if (!allowed(2) || k >= cfg.titles.size()) ok = false;
                else if (titleOn && cfg.titleName == cfg.titles[k].name) setTitle(false);
                else {
                    cfg.titleName = cfg.titles[k].name;
                    cfg.titleRole = cfg.titles[k].role;
                    titleDirty = true;
                    titleOn = false;
                    titleA = 0;
                    setTitle(true);
                }
            } else if (c.action == "logo") {
                if (!allowed(2)) ok = false; else logoOn = !logoOn;
            } else if (c.action == "muet") {
                const int i = indexByName(arg);
                if (!allowed(4) || i < 0 || cams[size_t(i)].media) ok = false;
                else { auto& m = mixCh(arg).s; m.mute = !m.mute; }
            } else if (c.action == "rec") {
                if (!allowed(5)) ok = false; else toggleRec();
            } else if (c.action == "direct") {
                if (!allowed(6)) ok = false;
                else if (liveCount()) stopLive();
                else startLive();
            } else if (c.action == "noir") {
                if (!allowed(1)) ok = false; else ftb = !ftb;
            } else ok = false;
            logEvent(L"Écran distant " + std::wstring(kRoleNames[c.role]) + L" (" + widen(c.ip) + L") : " + widen(c.action) + (arg.empty() ? L"" : L" " + arg) +
                     (ok ? L"" : L" — refusé"), !ok);
        }
        if (remote.running() && stageT - remoteStateAt > std::chrono::milliseconds(250)) {   // état publié 4 fois par seconde
            remoteStateAt = stageT;
            for (auto& cl : remote.clients()) {
                const std::string k = cl.ip + "#" + std::to_string(cl.role);
                if (remoteSeen.insert(k).second)
                    logEvent(std::wstring(cl.role == 3 ? L"Monitor" : L"Télécommande") + L" connecté(e) : " + widen(cl.ip) + L" · " + kRoleNames[cl.role]);
            }
            auto js = [](const std::wstring& s) {
                std::string o = "\"";
                for (char ch : narrow(s)) {
                    if (ch == '"' || ch == '\\') { o += '\\'; o += ch; }
                    else if (uint8_t(ch) < 0x20) o += ' ';
                    else o += ch;
                }
                return o + "\"";
            };
            auto num = [](double v) { char b[32]; std::snprintf(b, sizeof b, "%.1f", std::isfinite(v) ? v : -90.0); return std::string(b); };
            remotePeak = std::max(std::max(mixer.pgmDb[0], mixer.pgmDb[1]), remotePeak - 0.5f);
            const auto secsOf = [&](auto t0) { return long(std::chrono::duration_cast<std::chrono::seconds>(stageT - t0).count()); };
            std::string j = "{\"projet\":" + js(cfg.project) + ",\"pro\":" + (cfg.pro ? "true" : "false");
            j += ",\"pgm\":" + js(n ? cams[size_t(std::clamp(pgm, 0, n - 1))].name : L"");
            j += ",\"pvw\":" + js(n && cfg.pro ? cams[size_t(std::clamp(pvw, 0, n - 1))].name : L"");
            j += ",\"sources\":[";
            for (int i = 0; i < n; ++i) {
                const Camera& c = cams[size_t(i)];
                if (c.replay) continue;
                const auto lv = levels.find(c.id);
                const MixerInput* mi = !c.media ? mixer.find(narrow(c.name)) : nullptr;
                j += std::string(j.back() == '[' ? "" : ",") + "{\"n\":" + js(c.name) + ",\"k\":\"" + (c.compo ? "compo" : c.media ? "media" : "cam") + "\"";
                j += ",\"a\":" + std::string(!c.media && c.main ? "true" : "false") + ",\"mute\":" + (mi && mi->s.mute ? "true" : "false");
                j += ",\"db\":" + num(lv == levels.end() ? -90 : lv->second);
                if (c.media && !c.compo) j += ",\"d\":" + js(c.video ? mmss(c.video->durationS()) : L"image");
                j += "}";
            }
            j += "],\"titres\":[";
            for (size_t k = 0; k < cfg.titles.size(); ++k) j += std::string(k ? "," : "") + "{\"n\":" + js(cfg.titles[k].name) + ",\"r\":" + js(cfg.titles[k].role) + "}";
            j += "],\"titreOn\":" + std::string(titleOn ? "true" : "false") + ",\"titreNom\":" + js(cfg.titleName) + ",\"logoOn\":" + (logoOn ? "true" : "false");
            j += ",\"ftb\":" + std::string(ftb ? "true" : "false") + ",\"trans\":" + js(kTransNames[std::clamp(cfg.trans, 0, int(kTransCount) - 1)]) + ",\"transMs\":" + std::to_string(cfg.autoMs);
            j += ",\"rec\":" + std::to_string(rec.active() ? secsOf(rec.started) : -1L) + ",\"live\":" + std::to_string(liveCount() ? secsOf(liveStarted) : -1L);
            j += ",\"audio\":{\"l\":" + num(mixer.pgmDb[0]) + ",\"r\":" + num(mixer.pgmDb[1]) + ",\"lufs\":" + num(mixer.loud.integrated) + ",\"mom\":" + num(mixer.loud.momentary) +
                 ",\"crete\":" + num(remotePeak) + "}";
            j += ",\"msg\":" + js(remoteMsg) + ",\"fw\":640,\"fh\":360,\"perms\":[";
            for (int r = 0; r < kRoleCount; ++r) {
                j += std::string(r ? "," : "") + "[";
                for (int p = 0; p < kPermRows; ++p) j += std::string(p ? "," : "") + std::to_string(prefs.perm[p][r]);
                j += "]";
            }
            j += "]}";
            remote.setState(std::move(j));
            for (int r = 0; r < kRoleCount; ++r) remote.setTalkAllowed(r, prefs.perm[8][r] > 0);
        }
        // --- intercom (bus isolé) : voix reçues -> casque ; micro de la régie tant que le bouton ou F9 est tenu
        for (auto& ch : remote.takeIncoming()) intercom.play(ch.src, ch.pcm.data(), ch.pcm.size());
        // cadreurs (Zu Camera, paquets « ZUA » sur la liaison SRT) -> casque de la régie + écrans distants
        const bool camTalk = prefs.perm[8][2] > 0;   // matrice : « Intercom : parler » pour le rôle Cadreur
        for (auto& c : cams) {
            if (!c.main) continue;
            for (auto& pcm : c.main->takeTalk()) {
                if (!camTalk || pcm.empty()) continue;
                const std::string nm = narrow(c.name);
                intercom.play("cam:" + nm, pcm.data(), pcm.size());
                remote.pushTalk("cam:" + nm, nm, pcm.data(), pcm.size());
            }
        }
        // tout le bus (régie, écrans distants, autres cadreurs) -> chaque cadreur, sauf sa propre voix
        for (auto& ch : remote.takeForCameras()) {
            uint8_t id = 0;
            for (char k : ch.src) id = uint8_t(id * 31 + uint8_t(k));
            const std::string nm = ch.name.substr(0, 40);
            for (auto& c : cams) {
                if (!c.main || c.media || c.compo || !c.main->isConnected() || ch.src == "cam:" + narrow(c.name)) continue;
                for (size_t o = 0; o < ch.pcm.size(); o += 600) {
                    const size_t k = std::min<size_t>(600, ch.pcm.size() - o);
                    std::string p("ZUA", 3);
                    p += char(id);
                    p += char(nm.size());
                    p += nm;
                    p.append(reinterpret_cast<const char*>(ch.pcm.data() + o), k * 2);
                    c.main->sendControl(p);
                }
            }
        }
        {
            const bool f9 = GetForegroundWindow() == hwnd && GetAsyncKeyState(VK_F9) < 0;
            if (intercom.talking() != (icMouse || f9)) {
                intercom.talk(icMouse || f9);
                if (intercom.talking()) logEvent(L"Intercom : la régie parle (" + std::to_wstring(remote.listeners()) + L" écran(s) à l'écoute)");
                chromeDirty = true;
            }
            icTalkers = remote.talkers();
            std::set<std::string> now(icTalkers.begin(), icTalkers.end());
            now.erase("Régie");
            for (const auto& s : now) if (!icHeard.count(s)) logEvent(L"Intercom : " + widen(s) + L" parle");
            if (now != icHeard) chromeDirty = true;
            icHeard = std::move(now);
        }
        const bool proMode = cfg.pro;
        const auto tiles = proMode ? proTiles(n) : simpleTiles(n + 1);
        int adjIdx = -1;
        if (!adjPath.empty() && !proMode)
            for (int i = 0; i < n; ++i) if (cams[size_t(i)].media && !cams[size_t(i)].compo && cams[size_t(i)].path == adjPath) { adjIdx = i; break; }
        if (adjIdx < 0 && !adjPath.empty()) { adjPath.clear(); chromeDirty = true; }
        const int shown = std::min<int>(n, int(tiles.size()) - (proMode ? 0 : 1));
        const RECT addTile = proMode ? kPAddSource : tiles[size_t(std::min<int>(n, int(tiles.size()) - 1))];
        const int audioIdx = !n ? -1 : (cfg.afv ? pgm : std::max(0, indexByName(cfg.audioFixed) < 0 ? pgm : indexByName(cfg.audioFixed)));

        // --- perte de la caméra à l'antenne : image gelée, puis bascule vers la caméra de secours (réglage par appareil)
        if (!home && n && !tr.active()) {
            const void* f = pgmFrames[size_t(pgm)].get();
            const auto tnow = std::chrono::steady_clock::now();
            if (f != lostFrame || pgm != lostPgm) { lostFrame = f; lostPgm = pgm; lostAt = tnow; }
            else if (!cams[size_t(pgm)].media) {
                int freeze = 0;
                std::wstring fb;
                {
                    std::lock_guard<std::mutex> lk(pairing.mu);
                    if (const Device* d = pairing.find(cams[size_t(pgm)].key)) { freeze = d->freezeMs; fb = d->fallback; }
                }
                const int to = fb.empty() ? -1 : indexByName(fb);
                if (to >= 0 && to != pgm && pgmFrames[size_t(to)] && tnow - lostAt > std::chrono::milliseconds(freeze)) {
                    say(L"Perte de " + cams[size_t(pgm)].name + L" à l'antenne : bascule vers " + fb);
                    std::printf("[secours] %s perdue -> %s\n", narrow(cams[size_t(pgm)].name).c_str(), narrow(fb).c_str());
                    startTransition(to, kCut, 0);
                }
            }
        }
        // --- écran Sources : caméras listées, caméra choisie, demande de connexion en tête de file
        std::vector<int> srcRows;
        for (int i = 0; i < n; ++i) if (!cams[size_t(i)].media) srcRows.push_back(i);
        int selIdx = -1;
        for (int i : srcRows) if (cams[size_t(i)].id == srcSel) selIdx = i;
        if (selIdx < 0 && !srcRows.empty()) { selIdx = srcRows[0]; srcSel = cams[size_t(selIdx)].id; }
        Device selDev;
        bool selKnown = false;
        PendView pend;
        std::wstring pairCode;
        {
            std::lock_guard<std::mutex> lk(pairing.mu);
            if (selIdx >= 0) if (const Device* d = pairing.find(cams[size_t(selIdx)].key)) { selDev = *d; selKnown = true; }
            pend.count = int(pairing.pending.size());
            if (!pairing.pending.empty()) {
                auto& p = pairing.pending.front();
                pend.key = p.key; pend.ip = p.ip; pend.caps = p.caps; pend.model = p.model; pend.cam = p.cam;
                for (auto& s : p.srcs) if (s->label().find("/main") != std::string::npos) pend.stat = s->status();
            }
            pairCode = widen(pairing.code);
        }
        if (pend.key != pendShownKey) { pendShownKey = pend.key; pendLabel.clear(); if (focus == 50) focus = 0; }
        const std::string selKey = selIdx >= 0 ? cams[size_t(selIdx)].key : std::string();
        if (selKey != selLoadedFor) { selLoadedFor = selKey; selLabel = selDev.label; if (focus == 51) focus = 0; }
        auto editSel = [&](auto change) {   // modifie l'appareil choisi, enregistre, envoie au téléphone
            if (selIdx < 0) return;
            Device copy;
            {
                std::lock_guard<std::mutex> lk(pairing.mu);
                Device* d = pairing.find(selKey);
                if (!d) return;
                change(*d);
                pairing.save();
                copy = *d;
            }
            pushDevice(cams[size_t(selIdx)], copy);
        };
        auto acceptPending = [&] {
            std::vector<std::unique_ptr<Source>> moved;
            {
                std::lock_guard<std::mutex> lk(pairing.mu);
                auto it = std::find_if(pairing.pending.begin(), pairing.pending.end(), [&](const Pairing::Pending& p) { return p.key == pend.key; });
                if (it == pairing.pending.end()) return;
                moved = std::move(it->srcs);
                Device d;
                d.key = it->key;
                d.model = it->model;
                d.label = pendLabel;
                pairing.known.push_back(d);
                pairing.save();
                pairing.pending.erase(it);
            }
            std::string newId;
            for (auto& s : moved) {
                s->sendControl("ZU NAME " + narrow(pendLabel));
                std::string id, role, cam;
                splitLabel(s->label(), id, role, cam);
                newId = id;
                reg.add(std::move(s));
            }
            if (!newId.empty()) srcSel = newId;
            std::printf("[appairage] %s accepté\n", pend.key.c_str());
            say((pend.model.empty() ? pend.cam : pend.model) + L" acceptée comme Cadreur");
            focus = 0;
        };
        auto refusePending = [&] {
            std::lock_guard<std::mutex> lk(pairing.mu);
            auto it = std::find_if(pairing.pending.begin(), pairing.pending.end(), [&](const Pairing::Pending& p) { return p.key == pend.key; });
            if (it == pairing.pending.end()) return;
            pairing.refused.insert(it->key);
            for (auto& s : it->srcs) { s->sendControl("ZU REFUSE"); pairing.refusing.emplace_back(std::move(s), std::chrono::steady_clock::now()); }
            pairing.pending.erase(it);
            pairing.notice = L"Demande refusée";
            focus = 0;
        };
        auto revoke = [&](int i) {   // l'appareil devra redemander l'accès
            if (tr.active() || i < 0 || i >= n) return;
            {
                std::lock_guard<std::mutex> lk(pairing.mu);
                auto& k = pairing.known;
                k.erase(std::remove_if(k.begin(), k.end(), [&](const Device& d) { return d.key == cams[size_t(i)].key; }), k.end());
                pairing.save();
            }
            say(cams[size_t(i)].name + L" révoquée");
            reg.remove(size_t(i));
            if (i == pgm) pgmId.clear();
            if (i == pvw) pvwId.clear();
            srcSel.clear();
        };


        // ================================================ RÉGLAGES, APPAREILS & RÔLES (maquette 13) — depuis l'accueil ou la régie
        auto revokeKey = [&](const std::string& key) {   // l'appareil devra redemander l'accès
            if (tr.active()) { say(L"Attendez la fin de la transition"); return; }
            std::wstring name;
            {
                std::lock_guard<std::mutex> lk(pairing.mu);
                auto& k = pairing.known;
                for (auto& d : k) if (d.key == key) name = d.model;
                k.erase(std::remove_if(k.begin(), k.end(), [&](const Device& d) { return d.key == key; }), k.end());
                pairing.seen.erase(key);
                pairing.save();
            }
            for (int i = n - 1; i >= 0; --i) {
                if (cams[size_t(i)].media || cams[size_t(i)].key != key) continue;
                if (cams[size_t(i)].id == pgmId) pgmId.clear();
                if (cams[size_t(i)].id == pvwId) pvwId.clear();
                std::lock_guard<std::mutex> lk(reg.mu);
                for (size_t j = 0; j < reg.cams.size(); ++j)
                    if (reg.cams[j].id == cams[size_t(i)].id) {
                        if (reg.cams[j].main) reg.cams[j].main->stop();
                        if (reg.cams[j].proxy) reg.cams[j].proxy->stop();
                        reg.cams.erase(reg.cams.begin() + std::ptrdiff_t(j));
                        break;
                    }
            }
            say((name.empty() ? prettyKey(key) : name) + L" révoqué : il devra redemander l'accès");
        };
        auto pickFolder = [&]() -> std::wstring {
            std::wstring result;
            std::thread t([&] {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                BROWSEINFOW bi{};
                bi.hwndOwner = hwnd;
                bi.lpszTitle = L"Dossier des enregistrements";
                bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                if (PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi)) {
                    wchar_t buf[MAX_PATH] = {};
                    if (SHGetPathFromIDListW(pidl, buf)) result = buf;
                    CoTaskMemFree(pidl);
                }
                CoUninitialize();
            });
            t.join();
            return result;
        };
        auto devices = [&] {
            std::lock_guard<std::mutex> lk(pairing.mu);
            return pairing.known;
        };
        auto settingsEvent = [&](const Ev& e) {
            if (remoteMsgFocus && setSec == 3 && (e.type == Ev::Char || e.type == Ev::Key)) {   // saisie du message aux écrans distants
                if (e.type == Ev::Key) { if (e.code == VK_ESCAPE) remoteMsgFocus = false; return; }
                const wchar_t ch = wchar_t(e.code);
                if (ch == 8) { if (!remoteMsgEdit.empty()) remoteMsgEdit.pop_back(); }
                else if (ch == 13) { remoteMsg = remoteMsgEdit; remoteMsgFocus = false; if (!remoteMsg.empty()) logEvent(L"Message aux écrans : " + remoteMsg); }
                else if (ch >= 32 && remoteMsgEdit.size() < 140) remoteMsgEdit += ch;
                return;
            }
            if (e.type == Ev::Key && e.code == VK_ESCAPE) { setView = false; chromeDirty = true; return; }
            if (e.type != Ev::Down) return;
            const int x = e.x, y = e.y;
            if (inside(kSBack, x, y)) { setView = false; chromeDirty = true; return; }
            for (int i = 0; i < kNavCount; ++i)
                if (inside(navRow(i), x, y)) {
                    setSec = i;
                    if (i == 3 && fwState != 1) checkFirewall();
                    return;
                }
            // colonne de droite (toujours visible)
            auto cycle = [](const int* v, int count, int cur) {
                int k = 0;
                while (k < count && v[k] != cur) ++k;
                return v[(k + 1) % count];
            };
            if (inside(kGBitrate, x, y) || (setSec == 5 && inside(kGBitrate2, x, y))) {
                prefs.bitrateK = cycle(kBitrates, 5, prefs.bitrateK);
                opt.bitrate = prefs.bitrateK * 1000;
                prefs.save();
                say(rec.encoding() ? L"Nouveau débit : au prochain enregistrement ou direct" : L"Débit enregistré");
                return;
            }
            if (inside(kGLatency, x, y)) {
                prefs.latencyMs = cycle(kLatencies, 6, prefs.latencyMs);
                prefs.save();
                say(L"Latence SRT : appliquée au prochain lancement de la régie");
                return;
            }
            if (inside(kGCode, x, y) || inside(kGManual, x, y)) {
                if (inside(kGCode, x, y)) prefs.codeRequired = !prefs.codeRequired;
                else prefs.manualAccept = !prefs.manualAccept;
                {
                    std::lock_guard<std::mutex> lk(pairing.mu);
                    pairing.codeRequired = prefs.codeRequired;
                    pairing.manualAccept = prefs.manualAccept;
                }
                prefs.save();
                return;
            }
            if (inside(kGFw, x, y)) { checkFirewall(); return; }
            // rubrique du centre
            if (setSec == 0 || setSec == 2 || setSec == 3 || setSec == 4) {
                for (int r = 0; r < kPermRows; ++r)
                    for (int c = 0; c < kRoleCount; ++c)
                        if (inside(permCell(r, c), x, y)) {
                            if (c == 0 && r == kPermRows - 1) { say(L"Le réalisateur garde toujours la gestion des appareils"); return; }
                            prefs.perm[r][c] = (prefs.perm[r][c] + 2) % 3;   // oui -> limité -> non -> oui
                            prefs.save();
                            return;
                        }
            }
            if (setSec == 3) {   // écrans distants : codes, message
                if (inside(kGRCodes, x, y)) { newRemoteCodes(); remoteSeen.clear(); say(L"Nouveaux codes : les écrans distants doivent se reconnecter"); return; }
                if (inside(kGRMsg, x, y)) { remoteMsgFocus = true; return; }
                if (inside(kGRSend, x, y)) { remoteMsg = remoteMsgEdit; remoteMsgFocus = false; say(remoteMsg.empty() ? L"Message effacé" : L"Message envoyé aux écrans distants"); if (!remoteMsg.empty()) logEvent(L"Message aux écrans : " + remoteMsg); return; }
                if (inside(kGRClear, x, y)) { remoteMsg.clear(); remoteMsgEdit.clear(); remoteMsgFocus = false; return; }
                remoteMsgFocus = false;
            }
            if (setSec == 0 || setSec == 1 || setSec == 2 || setSec == 4) {
                const auto devs = devices();
                const int top = setSec == 1 ? 140 : 720, maxRows = setSec == 1 ? 15 : 6;
                for (int i = 0; i < int(devs.size()) && i < maxRows; ++i) {
                    const RECT r = devRow(i, top);
                    if (inside(devRevoke(r), x, y)) { revokeKey(devs[size_t(i)].key); return; }
                    if (inside(devRole(r), x, y)) {
                        std::lock_guard<std::mutex> lk(pairing.mu);
                        if (Device* d = pairing.find(devs[size_t(i)].key)) { d->role = (d->role + 1) % kRoleCount; pairing.save(); }
                        return;
                    }
                }
            }
            if (setSec == 5) {
                if (inside(kGDirPick, x, y)) {
                    const std::wstring d = pickFolder();
                    if (!d.empty()) {
                        if (rec.active()) { say(L"Arrêtez l'enregistrement avant de changer de dossier"); return; }
                        opt.outDir = narrow(d);
                        prefs.outDir = opt.outDir;
                        prefs.save();
                        say(L"Les prochains enregistrements iront dans " + d);
                    }
                } else if (inside(kGDirOpen, x, y)) {
                    CreateDirectoryW(widen(opt.outDir).c_str(), nullptr);
                    ShellExecuteW(nullptr, L"open", widen(opt.outDir).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
            }
            if (setSec == 6 && !home && inside(kGKeys, x, y)) { setView = false; macView = true; chromeDirty = true; }
            if (setSec == 8 && inside(kGLogOpen, x, y)) ShellExecuteW(nullptr, L"open", widen(appData).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        };
        auto drawSettings = [&] {
            const auto devs = devices();
            std::string code;
            {
                std::lock_guard<std::mutex> lk(pairing.mu);
                code = pairing.code;
            }
            auto connectedKey = [&](const std::string& key) {
                for (auto& c : cams) if (!c.media && c.key == key && c.main && c.main->isConnected()) return true;
                return false;
            };
            ui.begin();
            ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
            ui.fill(rf(0, 0, W, 76), Color{0.055f, 0.06f, 0.07f});
            ui.fill(rf(0, 75, W, 76), line);
            button(kSBack, home ? L"← Accueil" : L"← Régie", btn, colors::text);
            ui.text(L"Réglages", rf(168, 0, 460, 76), Font::Normal, colors::text);
            if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(470, 0, 1500, 76), Font::Small, amber, Align::Center);
            ui.text(L"Réglages de cette machine (tous les projets)", rf(1500, 0, 1900, 76), Font::Small, colors::dim, Align::Right);

            // ---- rubriques
            card(kGNav);
            static const wchar_t* nav[kNavCount] = {L"Rôles & permissions", L"Appareils autorisés", L"Sécurité & clés", L"Réseau", L"Performances",
                                                    L"Enregistrement", L"Contrôleurs & MIDI", L"Langue & interface", L"Journal & diagnostic", L"À propos & licences"};
            for (int i = 0; i < kNavCount; ++i) {
                const RECT r = navRow(i);
                if (i == setSec) { ui.fill(rf(r), blueDeep, 8); ui.frame(rf(r), blue, 2.f, 8); }
                ui.text(nav[i], rf(float(r.left) + 18, float(r.top), float(r.right) - 8, float(r.bottom)), i == setSec ? Font::Button : Font::Body, colors::text);
            }

            auto devList = [&](int top, int maxRows) {
                if (devs.empty()) ui.text(L"Aucun appareil autorisé : les caméras demandent l'accès à leur première connexion (écran Sources).",
                                          rf(360, float(top), 1372, float(top) + 48), Font::Body, colors::dim);
                for (int i = 0; i < int(devs.size()) && i < maxRows; ++i) {
                    const Device& d = devs[size_t(i)];
                    const RECT r = devRow(i, top);
                    ui.fill(rf(float(r.left), float(r.bottom) + 3, float(r.right), float(r.bottom) + 4), line);
                    std::wstring nm = d.model.empty() ? L"Zu Camera" : d.model;
                    if (!d.label.empty()) nm += L" — " + d.label;
                    ui.text(nm, rf(float(r.left), float(r.top), float(r.left) + 262, float(r.bottom)), Font::Button, colors::text);
                    const RECT rr = devRole(r);
                    ui.frame(rf(rr), line, 1.f, 6);
                    ui.text(kRoleNames[d.role], rf(rr), Font::Body, colors::text, Align::Center);
                    ui.text(L"clé " + prettyKey(d.key), rf(float(r.left) + 450, float(r.top), float(r.left) + 680, float(r.bottom)), Font::Mono, colors::text);
                    std::wstring st;
                    const bool on = connectedKey(d.key);
                    if (on) st = L"connecté";
                    else {
                        std::lock_guard<std::mutex> lk(pairing.mu);
                        auto it = pairing.seen.find(d.key);
                        st = it != pairing.seen.end() ? L"vu à " + it->second : L"pas encore vu";
                    }
                    ui.text(st, rf(float(r.left) + 690, float(r.top), float(r.right) - 160, float(r.bottom)), Font::Body, on ? green : colors::dim);
                    button(devRevoke(r), L"Révoquer", btn, colors::text);
                }
            };
            const bool permPage = setSec == 0 || setSec == 2 || setSec == 3 || setSec == 4;
            if (permPage) {
                card(kGPerm);
                label(L"RÔLES & PERMISSIONS", 360, 96);
                ui.text(L"Chaque commande reçue d'un appareil sera vérifiée selon son rôle. Clic sur une case : Oui → Limité → —.",
                        rf(360, 120, 1372, 150), Font::Small, colors::dim);
                ui.text(L"PERMISSION", rf(372, 152, 690, 182), Font::Label, colors::dim);
                for (int c = 0; c < kRoleCount; ++c)
                    ui.text(upper(kRoleNames[c]), rf(permColX(c) - 80, 152, permColX(c) + 80, 182), Font::Label, colors::dim, Align::Center);
                for (int r = 0; r < kPermRows; ++r) {
                    const float y = 186.f + float(r) * 44.f;
                    ui.fill(rf(360, y + 42, 1372, y + 43), line);
                    ui.text(kPermNames[r], rf(372, y, 696, y + 42), Font::Body, colors::text);
                    for (int c = 0; c < kRoleCount; ++c) {
                        const int v = prefs.perm[r][c];
                        ui.text(v == 2 ? L"Oui" : v == 1 ? L"Limité" : L"—", rf(permCell(r, c)), Font::Button, v == 2 ? green : v == 1 ? amber : colors::dim, Align::Center);
                    }
                }
                ui.text(L"Les caméras (Cadreur) et les écrans distants Monitor / Télécommande (Réglages → Réseau) suivent ces permissions.",
                        rf(360, 628, 1372, 656), Font::Small, colors::dim);
                if (setSec == 3) {   // ---- écrans distants : MONITOR & TÉLÉCOMMANDE
                    card(kGDev);
                    label(L"ÉCRANS DISTANTS · MONITOR & TÉLÉCOMMANDE", 360, 688, 700);
                    const float m = 4.5f, q = 2, x0 = 360, y0 = 716;
                    if (remoteQr.size) {
                        const float side = (float(remoteQr.size) + 2 * q) * m;
                        ui.fill(rf(x0, y0, x0 + side, y0 + side), Color{1, 1, 1, 1}, 4);
                        for (int yy = 0; yy < remoteQr.size; ++yy)
                            for (int xx = 0; xx < remoteQr.size; ++xx)
                                if (remoteQr.at(xx, yy)) ui.fill(rf(x0 + (q + float(xx)) * m, y0 + (q + float(yy)) * m, x0 + (q + float(xx) + 1) * m, y0 + (q + float(yy) + 1) * m), Color{0, 0, 0, 1});
                    }
                    const float tx = 560;
                    ui.text(L"Sur un téléphone, une tablette ou un PC du même réseau, ouvrez dans le navigateur :", rf(tx, 712, 1372, 740), Font::Small, colors::dim);
                    ui.text(remote.running() ? L"http://" + widen(localIp()) + L":7480" : L"serveur arrêté (port TCP 7480 occupé ?)", rf(tx, 740, 1372, 786), Font::MonoBig, remote.running() ? colors::text : amber);
                    auto codeTxt = [](const std::string& c) { return c.size() == 6 ? widen(c.substr(0, 3) + " " + c.substr(3)) : widen(c); };
                    ui.text(L"Monitor (Observateur)", rf(tx, 800, 820, 840), Font::Body, colors::dim);
                    ui.text(codeTxt(remote.code(3)), rf(820, 800, 1010, 840), Font::MonoBig, colors::text);
                    ui.text(L"Télécommande (Assistant)", rf(tx, 846, 820, 886), Font::Body, colors::dim);
                    ui.text(codeTxt(remote.code(1)), rf(820, 846, 1010, 886), Font::MonoBig, colors::text);
                    button(kGRCodes, L"Nouveaux codes", btn, colors::text, Font::Body);
                    std::wstring who;
                    for (auto& cl : remote.clients()) who += (who.empty() ? L"" : L"  ·  ") + widen(cl.ip) + L" " + kRoleNames[cl.role];
                    ui.text(who.empty() ? L"Aucun écran connecté." : L"Connectés : " + who, rf(tx, 892, 1372, 924), Font::Small, who.empty() ? colors::dim : green);
                    ui.text(L"Message affiché sur les écrans distants" + std::wstring(remoteMsg.empty() ? L"" : L" (actuel : « " + remoteMsg + L" »)"), rf(360, 942, 1372, 974), Font::Small, colors::dim);
                    field(kGRMsg, remoteMsgEdit, remoteMsgFocus);
                    button(kGRSend, L"Envoyer", Color{0.2f, 0.45f, 0.95f}, colors::text, Font::Button, blue);
                    button(kGRClear, L"Effacer", btn, colors::text);
                    ui.text(remote.httpsReady() ? L"Intercom depuis un téléphone : https://" + widen(localIp()) + L":7480 (accepter l'avertissement du certificat)."
                                                : L"Les commandes reçues suivent la matrice ci-dessus. Les codes changent à chaque lancement.", rf(360, 1030, 1372, 1060), Font::Small, colors::dim);
                } else {
                card(kGDev);
                label(L"APPAREILS AUTORISÉS", 360, 688);
                devList(720, 6);
                }
            } else {
                card(kGMain);
                switch (setSec) {
                case 1:
                    label(L"APPAREILS AUTORISÉS", 360, 96);
                    ui.text(L"Clic sur le rôle pour le changer. Révoquer : l'appareil est déconnecté et devra redemander l'accès.", rf(360, 100, 1372, 132), Font::Small, colors::dim, Align::Right);
                    devList(140, 15);
                    break;
                case 5: {
                    label(L"ENREGISTREMENT", 360, 96);
                    ui.text(L"Dossier des enregistrements (PROGRAM, ISO, clips)", rf(360, 122, 1372, 152), Font::Body, colors::dim);
                    field(kGDir, widen(opt.outDir), false);
                    button(kGDirPick, L"Changer…", btn, colors::text);
                    button(kGDirOpen, L"Ouvrir", btn, colors::text);
                    ui.text(L"Débit PROGRAM (enregistrement et direct)", rf(360, 228, 1372, 258), Font::Body, colors::dim);
                    field(kGBitrate2, wfmt(L"%d Mb/s", prefs.bitrateK / 1000), false);
                    ui.text(L"Clic pour changer : 6 → 8 → 12 → 16 → 20 Mb/s", rf(716, 262, 1372, 310), Font::Small, colors::dim);
                    ui.textBlock(L"Format : MPEG-TS (lisible même si l'enregistrement est interrompu). L'enregistrement ISO de chaque caméra se règle par projet, "
                                 L"dans l'écran Diffusion & enregistrement. Les clips Instant Replay vont dans Documents\\Zu\\Replays.",
                                 rf(360, 340, 1372, 470), Font::Body, colors::dim);
                    break;
                }
                case 6:
                    label(L"CONTRÔLEURS", 360, 96);
                    ui.textBlock(L"Clavier : disponible (F1–F4 et F12 pour les macros, chiffres, Espace, Entrée, B, M…).\n"
                                 L"MIDI, Stream Deck / Companion et télécommande réseau : à venir. Ils utiliseront les rôles et permissions de cette page.",
                                 rf(360, 130, 1372, 260), Font::Body, colors::text);
                    if (!home) button(kGKeys, L"Voir les raccourcis ›", btn, colors::text);
                    break;
                case 7:
                    label(L"LANGUE & INTERFACE", 360, 96);
                    ui.text(L"Langue", rf(360, 130, 700, 170), Font::Body, colors::dim);
                    field(RECT{360, 170, 700, 214}, L"Français", false);
                    ui.text(L"Anglais dans une prochaine version.", rf(716, 170, 1372, 214), Font::Small, colors::dim);
                    ui.textBlock(L"L'interface est dessinée en 1920 × 1080 et s'adapte à la taille de la fenêtre. Couleurs : rouge = à l'antenne, vert = préparation, bleu = sélection.",
                                 rf(360, 250, 1372, 330), Font::Body, colors::dim);
                    break;
                case 8: {
                    label(L"JOURNAL & DIAGNOSTIC", 360, 96);
                    if (std::chrono::steady_clock::now() - logAt > std::chrono::seconds(1)) {
                        logAt = std::chrono::steady_clock::now();
                        std::ifstream in(widen(appData + "\\zu_regie.log").c_str());
                        std::vector<std::wstring> all;
                        for (std::string l; std::getline(in, l);) {
                            if (!l.empty() && l.back() == '\r') l.pop_back();
                            if (l.rfind("[profil]", 0) == 0) continue;   // une ligne par seconde : trop bavard ici
                            std::wstring w = widen(l);
                            if (w.size() > 100) w = w.substr(0, 97) + L"…";
                            all.push_back(w);
                        }
                        logLines.assign(all.size() > 24 ? all.end() - 24 : all.begin(), all.end());
                    }
                    ui.fill(rf(360, 126, 1372, 994), Color{0.02f, 0.022f, 0.028f}, 8);
                    for (size_t i = 0; i < logLines.size(); ++i)
                        ui.text(logLines[i], rf(376, 136 + float(i) * 35, 1460, 170 + float(i) * 35), Font::Mono, colors::text);
                    button(kGLogOpen, L"Ouvrir le dossier du journal", btn, colors::text);
                    ui.text(L"zu_regie.log, recréé à chaque lancement", rf(780, 1008, 1372, 1052), Font::Small, colors::dim);
                    break;
                }
                case 9: {
                    label(L"À PROPOS & LICENCES", 360, 96);
                    ui.text(L"Zu Régie v0.3.15", rf(360, 130, 1372, 180), Font::Large, colors::text);
                    ui.text(L"GLIS VISION · régie multicaméra : téléphones Android en SRT, PC Windows en régie.", rf(360, 180, 1372, 214), Font::Body, colors::dim);
                    const wchar_t* lic[][2] = {{L"Haivision SRT (libsrt 1.5.4, sans chiffrement)", L"MPL 2.0"}, {L"Microsoft Media Foundation, Direct3D 11, Direct2D, DirectWrite", L"composants de Windows"},
                                               {L"LLVM libc++ (Zig)", L"Apache 2.0 avec exception LLVM"}, {L"Code Zu (muxeur TS, mélangeur, QR, interface)", L"GLIS VISION"}};
                    for (int k = 0; k < 4; ++k) {
                        const float y = 250.f + float(k) * 48.f;
                        ui.text(lic[k][0], rf(360, y, 990, y + 44), Font::Body, colors::text);
                        ui.text(lic[k][1], rf(1000, y, 1372, y + 44), Font::Body, colors::dim, Align::Right);
                        ui.fill(rf(360, y + 44, 1372, y + 45), line);
                    }
                    ui.text(L"GPU : " + hw.gpu + L" · " + hw.windows, rf(360, 470, 1372, 504), Font::Small, colors::dim);
                    break;
                }
                default: break;
                }
            }

            // ---- colonne de droite
            auto rowKV = [&](float y, const std::wstring& k, const std::wstring& v, Color vc = colors::text, Font f = Font::Body) {
                ui.text(k, rf(1420, y, 1560, y + 34), Font::Body, colors::dim);
                ui.text(v, rf(1564, y, 1900, y + 34), f, vc);
            };
            card(kGPerf);
            if (setSec == 4) ui.frame(rf(kGPerf), blue, 2.f, 12);
            label(L"PERFORMANCES", 1420, 92);
            rowKV(122, L"GPU", hw.gpu);
            rowKV(156, L"Encodeur", hw.encoder);
            rowKV(190, L"Décodage", hw.decoder);
            rowKV(224, L"Charge", wfmt(L"CPU %.0f %% · ", cpu) + std::to_wstring(lateFrames) + (lateFrames > 1 ? L" images perdues" : L" image perdue"));
            ui.text(L"Débit PROGRAM", rf(1420, 258, 1890, 288), Font::Small, colors::dim);
            field(kGBitrate, wfmt(L"%d Mb/s (clic pour changer)", prefs.bitrateK / 1000), false);
            ui.text(L"Latence SRT — au prochain lancement", rf(1420, 336, 1890, 366), Font::Small, colors::dim);
            field(kGLatency, std::to_wstring(prefs.latencyMs) + L" ms" + (prefs.latencyMs != opt.latencyMs ? wfmt(L" (actuelle : %d ms)", opt.latencyMs) : std::wstring(L" (clic pour changer)")), false);

            card(kGSec);
            if (setSec == 2) ui.frame(rf(kGSec), blue, 2.f, 12);
            label(L"SÉCURITÉ & CLÉS", 1420, 444);
            ui.textBlock(L"Clés de diffusion chiffrées par Windows (DPAPI) : jamais affichées ni écrites dans les journaux.", rf(1420, 472, 1890, 544), Font::Small, colors::dim);
            auto check = [&](const RECT& r, const wchar_t* t, bool on) {
                const RECT b{r.left, r.top + 6, r.left + 24, r.top + 30};
                ui.fill(rf(b), on ? blue : ui_colors::field, 5);
                ui.frame(rf(b), on ? blue : line, 1.5f, 5);
                if (on) ui.text(L"✓", rf(b), Font::Small, colors::text, Align::Center);
                ui.text(t, rf(float(r.left) + 36, float(r.top), float(r.right), float(r.bottom)), Font::Body, colors::text);
            };
            check(kGCode, L"Code d'accès obligatoire pour rejoindre", prefs.codeRequired);
            check(kGManual, L"Acceptation manuelle des nouveaux appareils", prefs.manualAccept);
            ui.text(L"Code d'appairage actuel", rf(1420, 650, 1640, 700), Font::Small, colors::dim);
            ui.text(code.size() == 6 ? widen(code.substr(0, 3) + " " + code.substr(3)) : widen(code), rf(1640, 650, 1890, 700), Font::MonoBig, colors::text, Align::Right);

            card(kGNet);
            if (setSec == 3) ui.frame(rf(kGNet), blue, 2.f, 12);
            label(L"RÉSEAU", 1420, 740);
            rowKV(772, L"Interface", hw.network);
            rowKV(810, L"Découverte", L"UDP 7400", colors::text, Font::Mono);
            std::wstring ports;
            for (int p : opt.srtPorts) ports += (ports.empty() ? L"UDP " : L" / ") + std::to_wstring(p);
            rowKV(848, L"Médias", ports + L" (SRT)", colors::text, Font::Mono);
            rowKV(886, L"Latence SRT", std::to_wstring(opt.latencyMs) + L" ms", colors::text, Font::Mono);
            const int fw = fwState;
            rowKV(924, L"Pare-feu", fw == 1 ? L"règle Zu présente" : fw == 0 ? L"aucune règle Zu trouvée" : L"vérification…", fw == 1 ? green : fw == 0 ? amber : colors::dim);
            if (fw == 0) ui.text(L"Réinstaller Zu Régie crée la règle (UDP 7401/7403).", rf(1420, 960, 1890, 996), Font::Small, colors::dim);
            button(kGFw, L"Vérifier le pare-feu", btn, colors::text);
            ui.end();
            ++chromeCount;
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            ComPtr<ID3D11Texture2D> back;
            swap->GetBuffer(0, IID_PPV_ARGS(&back));
            gpu.ctx->CopyResource(back.Get(), uiTex.Get());
            swap->Present(1, 0);
        };

        // ================================================ ACCUEIL (maquette 01)
        if (home) {
            if (setView) {   // Réglages ouverts depuis l'accueil
                for (const Ev& e : std::exchange(gEvents, {})) settingsEvent(e);
                if (setView) { drawSettings(); perSecond(); continue; }
            }
            for (auto& c : cams) if (c.main) c.main->takeAudio();   // les caméras restent connectées ; leur son est ignoré ici
            const int top0 = lastSession.found ? 232 : 116;         // ligne « Bonsoir… »
            const int tplTop = top0 + 144;
            const int recTop = showAll ? top0 + 144 : top0 + 144 + 244 + 56;
            const size_t recentMax = std::min<size_t>(projects.size(), showAll ? 8 : 4);
            const RECT bImport{712, top0 + 12, 934, top0 + 68}, bOpen{946, top0 + 12, 1160, top0 + 68}, bNew{1172, top0 + 12, 1420, top0 + 68};
            const RECT bIgnore{1000, 130, 1114, 186}, bResume{1126, 130, 1404, 186};
            const RECT bAll{1240, recTop - 40, 1420, recTop - 8}, bRetest{1474, 808, 1740, 852};
            const auto& tpls = templates();

            for (const Ev& e : std::exchange(gEvents, {})) {
                chromeDirty = true;
                if (e.type != Ev::Down || !home) continue;
                const int x = e.x, y = e.y;
                if (lastSession.found && inside(bIgnore, x, y)) { DeleteFileW(widen(sessionFile).c_str()); lastSession.found = false; }
                else if (lastSession.found && inside(bResume, x, y)) openProject(lastSession.project);
                else if (inside(bNew, x, y)) createProject(uniqueName(L"Nouveau projet"), nullptr);
                else if (inside(bImport, x, y)) say(L"Import .zupack : prochaine version");
                else if (inside(bOpen, x, y)) {
                    const std::wstring f = pickFile(hwnd, L"Projets Zu (*.txt)\0*.txt\0", L"Ouvrir un projet Zu");
                    if (!f.empty()) openProject(narrow(f));
                }
                else if (inside(kHFr, x, y)) say(L"Langue : français (anglais dans une prochaine version)");
                else if (inside(kHGear, x, y)) { setView = true; setSec = 0; checkFirewall(); }
                else if (!projects.empty() && inside(bAll, x, y)) showAll = !showAll;
                else if (inside(roleRect(1), x, y)) say(L"Mode Monitor : prochaine version");
                else if (inside(roleRect(2), x, y)) say(L"Mode Télécommande : prochaine version");
                else if (inside(bRetest, x, y)) { hw = detectHardware(gpu, opt.outDir, ip); say(L"Test matériel relancé"); }
                else {
                    if (!showAll)
                        for (size_t i = 0; i < tpls.size(); ++i)
                            if (inside(tplRect(int(i), tplTop), x, y)) { createProject(uniqueName(tpls[i].name), &tpls[i]); break; }
                    for (size_t i = 0; i < recentMax && home; ++i)
                        if (inside(recentRect(int(i), recTop), x, y)) openProject(projects[i].path);
                }
            }
            if (!home) continue;   // un projet vient de s'ouvrir : la régie s'affiche à l'image suivante

            if (chromeDirty || gFrameNo % 15 == 0) {
                chromeDirty = false;
                ui.begin();
                ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
                // barre du haut
                ui.text(L"ZU", rf(38, 0, 120, 84), Font::Title, colors::text);
                ui.text(L"Régie vidéo multicaméra", rf(124, 0, 700, 84), Font::Body, colors::dim);
                if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(620, 0, 1240, 84), Font::Small, amber, Align::Center);
                ui.text(L"v0.3.15 · " + hw.windows + L" · " + hw.host, rf(1100, 0, 1680, 84), Font::Mono, colors::dim, Align::Right);
                button(kHFr, L"FR", btn, colors::text);
                button(kHGear, L"⚙", btn, colors::text, Font::Large);
                ui.fill(rf(0, 84, W, 85), line);

                // production interrompue
                if (lastSession.found) {
                    const RECT b{38, 108, 1420, 208};
                    ui.fill(rf(b), Color{0.17f, 0.12f, 0.035f}, 12);
                    ui.frame(rf(b), Color{0.55f, 0.38f, 0.08f}, 1.5f, 12);
                    ui.text(L"⚠", rf(56, 108, 110, 208), Font::Large, amber, Align::Center);
                    ui.text(L"Production interrompue détectée", rf(120, 116, 990, 150), Font::Button, amber);
                    std::wstring d = L"« " + lastSession.name + L" » · fermée de façon inattendue il y a " + std::to_wstring(lastSession.minutesAgo) + L" min · " +
                                     std::to_wstring(lastSession.cams) + L" caméra" + (lastSession.cams > 1 ? L"s" : L"") + L" connue" + (lastSession.cams > 1 ? L"s" : L"");
                    if (lastSession.recMo > 0) d += fmt(L" · enregistrement récupérable (%.0f Mo)", lastSession.recMo);
                    ui.textBlock(d, rf(120, 150, 990, 204), Font::Body, Color{0.95f, 0.88f, 0.75f});
                    button(bIgnore, L"Ignorer", btn, colors::text);
                    button(bResume, L"Reprendre la production", amber, Color{0.1f, 0.07f, 0.02f}, Font::Button, amber);
                }

                // accueil
                SYSTEMTIME st;
                GetLocalTime(&st);
                ui.text(st.wHour >= 18 || st.wHour < 5 ? L"Bonsoir. Que produisons-nous ?" : L"Bonjour. Que produisons-nous ?",
                        rf(38, float(top0), 710, float(top0) + 56), Font::Title, colors::text);
                ui.text(L"Créez un projet vierge, partez d'un modèle ou rouvrez une production.", rf(38, float(top0) + 58, 760, float(top0) + 92), Font::Body, colors::dim);
                button(bImport, L"Importer un .zupack", btn, colors::text);
                button(bOpen, L"Ouvrir un projet…", btn, colors::text);
                button(bNew, L"+  Nouveau projet", blue, colors::text, Font::Button, blue);

                if (!showAll) {
                    label(L"MODÈLES DE PRODUCTION", 38, float(tplTop) - 34);
                    for (size_t i = 0; i < tpls.size(); ++i) {
                        const RECT r = tplRect(int(i), tplTop);
                        card(r);
                        ui.text(tpls[i].name, rf(float(r.left) + 22, float(r.top) + 10, float(r.right) - 12, float(r.top) + 46), Font::Normal, colors::text);
                        ui.textBlock(tpls[i].desc, rf(float(r.left) + 22, float(r.top) + 50, float(r.right) - 14, float(r.bottom) - 6), Font::Small, colors::dim);
                    }
                }
                label(L"PROJETS RÉCENTS", 38, float(recTop) - 34);
                if (!projects.empty()) ui.text(showAll ? L"Réduire" : L"Tout afficher (" + std::to_wstring(projects.size()) + L")", rf(bAll), Font::Body, blue, Align::Right);
                if (projects.empty())
                    ui.text(L"Aucun projet pour l'instant : choisissez un modèle ou « Nouveau projet ».", rf(38, float(recTop), 1420, float(recTop) + 40), Font::Body, colors::dim);
                for (size_t i = 0; i < recentMax; ++i) {
                    const RECT r = recentRect(int(i), recTop);
                    const auto& p = projects[i];
                    card(r);
                    ui.fill(rf(float(r.left) + 1, float(r.top) + 1, float(r.right) - 1, float(r.top) + 188), Color{0.13f, 0.14f, 0.17f}, 11);
                    ui.text(L"ZU", rf(float(r.left), float(r.top), float(r.right), float(r.top) + 188), Font::Huge, Color{0.2f, 0.21f, 0.25f}, Align::Center);
                    ui.text(p.name, rf(float(r.left) + 20, float(r.top) + 194, float(r.right) - 12, float(r.top) + 226), Font::Normal, colors::text);
                    std::wstring info = friendlyDate(p.opened);
                    if (p.cams) info += L" · " + std::to_wstring(p.cams) + L" caméra" + (p.cams > 1 ? L"s" : L"");
                    info += p.pro ? L" · Pro" : L" · Simple";
                    ui.text(info, rf(float(r.left) + 20, float(r.top) + 226, float(r.right) - 12, float(r.top) + 254), Font::Small, colors::dim);
                }

                // rôle de ce PC
                card(RECT{1452, 104, 1882, 494});
                label(L"RÔLE DE CE PC", 1474, 112);
                static const wchar_t* roles[3][2] = {{L"Régie", L"Mixer, enregistrer, diffuser"},
                                                     {L"Monitor", L"Afficher le programme d'une régie"},
                                                     {L"Télécommande", L"Piloter une régie selon ses droits"}};
                for (int i = 0; i < 3; ++i) {
                    const RECT r = roleRect(i);
                    ui.fill(rf(r), i == 0 ? blueDeep : Color{0.07f, 0.075f, 0.09f}, 10);
                    ui.frame(rf(r), i == 0 ? blue : line, 1.5f, 10);
                    const float cx = float(r.left) + 36, cy = float(r.top + r.bottom) / 2;
                    if (i == 2) {
                        for (int k = 0; k < 4; ++k) ui.frame(rf(cx - 14 + (k % 2) * 16, cy - 14 + (k / 2) * 16, cx - 2 + (k % 2) * 16, cy - 2 + (k / 2) * 16), colors::text, 2, 2);
                    } else {
                        ui.frame(rf(cx - 16, cy - 12, cx + 16, cy + 10), i == 0 ? blue : colors::text, 2.5f, 3);
                        if (i == 0) ui.fill(rf(cx - 7, cy + 14, cx + 7, cy + 16), blue);
                        else ui.fill(rf(cx - 9, cy - 3, cx + 1, cy - 1), colors::text);
                    }
                    ui.text(roles[i][0], rf(float(r.left) + 72, float(r.top) + 8, float(r.right) - 90, float(r.top) + 44), Font::Normal, colors::text);
                    ui.text(roles[i][1], rf(float(r.left) + 72, float(r.top) + 44, float(r.right) - 12, float(r.bottom) - 8), Font::Small, colors::dim);
                    if (i == 0) ui.text(L"ACTIF", rf(float(r.right) - 100, float(r.top) + 8, float(r.right) - 16, float(r.top) + 44), Font::Mono, blue, Align::Right);
                }
                ui.textBlock(L"Le mode Caméra est disponible dans l'application Android Zu Camera.", rf(1474, 436, 1864, 490), Font::Small, colors::dim);

                // capacités détectées
                card(RECT{1452, 510, 1882, 866});
                label(L"CAPACITÉS DÉTECTÉES", 1474, 520);
                const std::pair<const wchar_t*, const std::wstring*> rows[6] = {
                    {L"GPU", &hw.gpu}, {L"Encodeur", &hw.encoder}, {L"Décodage", &hw.decoder},
                    {L"Réseau", &hw.network}, {L"Écrans", &hw.screens}, {L"Disque", &hw.disk}};
                for (int i = 0; i < 6; ++i) {
                    const float y = 556.f + float(i) * 36;
                    ui.text(rows[i].first, rf(1474, y, 1580, y + 34), Font::Body, colors::dim);
                    ui.text(*rows[i].second, rf(1580, y, 1872, y + 34), Font::Small, colors::text);
                }
                ui.textBlock(L"Mesuré au démarrage ; confirmé pendant la production.", rf(1474, 774, 1864, 806), Font::Small, colors::dim);
                button(bRetest, L"Relancer le test matériel", btn, colors::text);

                // réseau de production
                card(RECT{1452, 882, 1882, 1066});
                label(L"RÉSEAU DE PRODUCTION", 1474, 892);
                int connected = 0;
                for (auto& c : cams) connected += !c.media && c.main && c.main->isConnected();
                ui.dot(1482, 937, 7, green);
                ui.text(L"Prêt — ports " + portsText + L" ouverts", rf(1498, 920, 1872, 954), Font::Body, colors::text);
                ui.text(L"Découverte active · " + std::to_wstring(connected) + (connected > 1 ? L" caméras connectées" : L" caméra connectée"), rf(1498, 954, 1872, 984), Font::Small, colors::dim);
                ui.textBlock(hw.network.find(L"Wi-Fi") != std::wstring::npos
                                 ? L"Conseil : brancher la régie en Ethernet sur un routeur Wi-Fi dédié, bande 5 GHz."
                                 : L"Conseil : routeur Wi-Fi dédié, bande 5 GHz, pour les téléphones.",
                             rf(1474, 992, 1864, 1060), Font::Small, colors::dim);
                ui.end();
            }
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            for (size_t i = 0; i < recentMax; ++i) {   // vignettes des projets récents
                auto it = thumbs.find(projects[i].path);
                if (it == thumbs.end()) continue;
                const RECT r = recentRect(int(i), recTop);
                quad.draw(it->second.texture.Get(), uiTex.Get(), RECT{r.left + 1, r.top + 1, r.right - 1, r.top + 188}, 1.f);
            }
            over.begin();
            for (size_t i = 0; i < recentMax; ++i) {
                if (!thumbs.count(projects[i].path)) continue;
                const RECT r = recentRect(int(i), recTop);
                over.fill(rf(float(r.left) + 1, float(r.top) + 150, float(r.right) - 1, float(r.top) + 188), Color{0, 0, 0, 0.55f});
                over.text(projects[i].name, rf(float(r.left) + 14, float(r.top) + 150, float(r.right) - 10, float(r.top) + 188), Font::Label, colors::text);
            }
            over.end();
            {
                ComPtr<ID3D11Texture2D> back;
                swap->GetBuffer(0, IID_PPV_ARGS(&back));
                gpu.ctx->CopyResource(back.Get(), uiTex.Get());
                swap->Present(1, 0);
            }
            perSecond();
            continue;
        }


        mark(1);
        gStage = 2;
        // --- événements
        auto pickSource = [&](int i, bool dbl) {
            if (!proMode) { startTransition(i, kFade, 500); return; }   // Simple : fondu de 0,5 s
            if (dbl) { if (!tr.active()) { pgm = i; if (pvw == i && n > 1) pvw = (i + 1) % n; } }   // double-clic : CUT direct
            else pvw = i;
        };
        if (!gEvents.empty()) chromeDirty = true;
        for (const Ev& e : std::exchange(gEvents, {})) {
            if (e.type == Ev::Up) { icMouse = false; adjDrag = false; }
            if (e.type == Ev::Key && e.code == VK_F11) { toggleFullscreen(hwnd); continue; }
            if (setView) { settingsEvent(e); continue; }
            if (edView) {   // ------------------------------------------------ éditeur de scène & couches (maquette 04)
                viewDirty = true;
                if (cfg.compos.empty()) { edView = false; continue; }
                edCompo = std::clamp(edCompo, 0, int(cfg.compos.size()) - 1);
                Compo& cp = cfg.compos[size_t(edCompo)];
                if (edSel >= int(cp.layers.size())) edSel = int(cp.layers.size()) - 1;
                const float sc = float(kECanvas.right - kECanvas.left) / float(W);
                auto snapshot = [&]() { edUndo.push_back(cp); if (edUndo.size() > 60) edUndo.erase(edUndo.begin()); };
                auto undo = [&]() {
                    if (edUndo.empty()) { say(L"Rien à annuler"); return; }
                    cp.layers = edUndo.back().layers;
                    cp.bg = edUndo.back().bg;
                    edUndo.pop_back();
                    edSel = std::min(edSel, int(cp.layers.size()) - 1);
                    cfg.save();
                };
                auto srcNames = [&]() {
                    std::vector<std::wstring> v;
                    for (auto& c : cams) if (!c.media && c.main) v.push_back(c.name);
                    for (auto& c : cams) if (c.media && !c.compo && !c.replay) v.push_back(c.name);
                    return v;
                };
                auto fieldVal = [&](int f) -> int& {
                    CompoLayer& l = cp.layers[size_t(edSel)];
                    int* fs[] = {&l.x, &l.y, &l.w, &l.h, &l.op, &l.ct, &l.cb, &l.cl, &l.cr};
                    return *fs[f];
                };
                auto fixLayer = [&](CompoLayer& l) {
                    l.w = std::clamp(l.w, 16, 2 * W);
                    l.h = std::clamp(l.h, 16, 2 * H);
                    l.x = std::clamp(l.x, 16 - l.w, W - 16);
                    l.y = std::clamp(l.y, 16 - l.h, H - 16);
                    l.op = std::clamp(l.op, 0, 100);
                    l.ct = std::clamp(l.ct, 0, H - 16); l.cb = std::clamp(l.cb, 0, H - 16 - l.ct);
                    l.cl = std::clamp(l.cl, 0, W - 16); l.cr = std::clamp(l.cr, 0, W - 16 - l.cl);
                };
                auto applyField = [&]() {
                    if (edField >= 0 && edSel >= 0 && !edBuf.empty() && edBuf != L"-") {
                        const int v = _wtoi(edBuf.c_str());
                        if (v != fieldVal(edField)) {
                            snapshot();
                            fieldVal(edField) = v;
                            fixLayer(cp.layers[size_t(edSel)]);
                            cfg.save();
                        }
                    }
                    edField = -1;
                    edBuf.clear();
                };
                auto focusField = [&](int f) {
                    if (edSel < 0) return;
                    edField = f;
                    edBuf = std::to_wstring(fieldVal(f));
                    edFresh = true;
                };
                if (e.type == Ev::Char) {
                    if (edField < 0) continue;
                    const wchar_t ch = wchar_t(e.code);
                    if ((ch >= L'0' && ch <= L'9') || (ch == L'-' && (edFresh || edBuf.empty()))) {
                        if (edFresh) edBuf.clear();
                        edFresh = false;
                        if (edBuf.size() < 5) edBuf += ch;
                    } else if (ch == 8) { if (edFresh) edBuf.clear(); edFresh = false; if (!edBuf.empty()) edBuf.pop_back(); }
                    else if (ch == 13) applyField();
                    continue;
                }
                if (e.type == Ev::Key) {
                    const UINT k = e.code;
                    if (edField >= 0) {
                        if (k == VK_ESCAPE) { edField = -1; edBuf.clear(); }
                        else if (k == VK_TAB) { const int nf = (edField + 1) % 9; applyField(); focusField(nf); }
                        continue;
                    }
                    if (k == VK_ESCAPE) { if (edSel >= 0) edSel = -1; else { edView = false; chromeDirty = true; } }
                    else if (k == 'Z' && e.ctrl) undo();
                    else if (k == 'D' && e.ctrl && edSel >= 0) {
                        snapshot();
                        CompoLayer c = cp.layers[size_t(edSel)];
                        c.x += 40; c.y += 40;
                        fixLayer(c);
                        cp.layers.insert(cp.layers.begin() + edSel + 1, c);
                        ++edSel;
                        cfg.save();
                    } else if (k == VK_DELETE && edSel >= 0) {
                        snapshot();
                        cp.layers.erase(cp.layers.begin() + edSel);
                        edSel = -1;
                        cfg.save();
                    } else if ((k == VK_LEFT || k == VK_RIGHT || k == VK_UP || k == VK_DOWN) && edSel >= 0) {
                        snapshot();
                        const int st = e.ctrl ? 10 : 1;
                        CompoLayer& l = cp.layers[size_t(edSel)];
                        l.x += k == VK_LEFT ? -st : k == VK_RIGHT ? st : 0;
                        l.y += k == VK_UP ? -st : k == VK_DOWN ? st : 0;
                        fixLayer(l);
                        cfg.save();
                    }
                    continue;
                }
                if (e.type == Ev::Move || e.type == Ev::Up) {
                    if (!edDrag || edSel < 0) continue;
                    CompoLayer& l = cp.layers[size_t(edSel)];
                    const int px = int(std::lround(float(e.x - kECanvas.left) / sc)), py = int(std::lround(float(e.y - kECanvas.top) / sc));
                    const int dx = px - edX0, dy = py - edY0;
                    const CompoLayer& s0 = edStart;
                    edGuideX = edGuideY = -1;
                    if (edDrag == 1) {
                        l.x = s0.x + dx;
                        l.y = s0.y + dy;
                        if (edSnap) {   // magnétisme : bords et centres de l'image, des zones sûres et des autres couches
                            std::vector<int> tx{0, W / 2, W}, ty{0, H / 2, H};
                            if (edSafe) { tx.push_back(W / 20); tx.push_back(W - W / 20); ty.push_back(H / 20); ty.push_back(H - H / 20); }
                            for (int q = 0; q < int(cp.layers.size()); ++q) {
                                if (q == edSel || !cp.layers[size_t(q)].vis) continue;
                                const CompoLayer& o = cp.layers[size_t(q)];
                                tx.push_back(o.x); tx.push_back(o.x + o.w); tx.push_back(o.x + o.w / 2);
                                ty.push_back(o.y); ty.push_back(o.y + o.h); ty.push_back(o.y + o.h / 2);
                            }
                            const int th = int(10 / sc);
                            int best = th + 1, adj = 0;
                            for (int t : tx) for (int off : {0, l.w / 2, l.w}) if (std::abs(l.x + off - t) < best) { best = std::abs(l.x + off - t); adj = t - (l.x + off); edGuideX = t; }
                            if (best <= th) l.x += adj; else edGuideX = -1;
                            best = th + 1; adj = 0;
                            for (int t : ty) for (int off : {0, l.h / 2, l.h}) if (std::abs(l.y + off - t) < best) { best = std::abs(l.y + off - t); adj = t - (l.y + off); edGuideY = t; }
                            if (best <= th) l.y += adj; else edGuideY = -1;
                        }
                    } else if (edDrag <= 5) {   // coin : proportions gardées, coin opposé fixe
                        const bool left = edDrag == 2 || edDrag == 5, top = edDrag == 2 || edDrag == 3;
                        int nw = std::max(32, s0.w + (left ? -dx : dx));
                        if (s0.h > 0 && s0.w > 0) {
                            const int nhy = std::max(18, s0.h + (top ? -dy : dy));
                            nw = std::max(nw, nhy * s0.w / s0.h);   // suit le plus grand des deux mouvements
                            if (std::abs(dx) * s0.h < std::abs(dy) * s0.w) nw = std::max(32, nhy * s0.w / s0.h);
                            else nw = std::max(32, s0.w + (left ? -dx : dx));
                        }
                        const int nh = std::max(18, nw * s0.h / std::max(1, s0.w));
                        l.w = nw;
                        l.h = nh;
                        l.x = left ? s0.x + s0.w - nw : s0.x;
                        l.y = top ? s0.y + s0.h - nh : s0.y;
                    } else {
                        if (edDrag == 6) { l.y = std::min(s0.y + dy, s0.y + s0.h - 18); l.h = s0.y + s0.h - l.y; }
                        if (edDrag == 7) l.w = std::max(32, s0.w + dx);
                        if (edDrag == 8) l.h = std::max(18, s0.h + dy);
                        if (edDrag == 9) { l.x = std::min(s0.x + dx, s0.x + s0.w - 32); l.w = s0.x + s0.w - l.x; }
                    }
                    fixLayer(l);
                    if (e.type == Ev::Up) {
                        edDrag = 0;
                        edGuideX = edGuideY = -1;
                        if (l.x == s0.x && l.y == s0.y && l.w == s0.w && l.h == s0.h && !edUndo.empty()) edUndo.pop_back();   // simple clic : rien n'a changé
                        else cfg.save();
                    }
                    continue;
                }
                if (e.type != Ev::Down) continue;
                const int x = e.x, y = e.y;
                if (edField >= 0 && !inside(edFieldRect(edField), x, y)) applyField();
                if (inside(kEBack, x, y)) { edView = false; edSel = -1; chromeDirty = true; continue; }
                if (inside(kEName, x, y)) { edCompo = (edCompo + 1) % int(cfg.compos.size()); edSel = -1; edUndo.clear(); continue; }
                if (inside(kENew, x, y)) { openEditor(cams, -1); say(L"Nouvelle scène : " + cfg.compos[size_t(edCompo)].name); continue; }
                if (inside(kEAlign, x, y)) {
                    if (edSel < 0) { say(L"Sélectionnez d'abord une couche"); continue; }
                    snapshot();
                    CompoLayer& l = cp.layers[size_t(edSel)];
                    const int mx = edSafe ? W / 20 : 0, my = edSafe ? H / 20 : 0;
                    switch (edAlign) {
                        case 0: l.x = (W - l.w) / 2; l.y = (H - l.h) / 2; break;
                        case 1: l.x = mx; break;
                        case 2: l.x = W - mx - l.w; break;
                        case 3: l.y = my; break;
                        case 4: l.y = H - my - l.h; break;
                        default: l.x = W - W / 20 - l.w; l.y = H - H / 16 - l.h; break;
                    }
                    fixLayer(l);
                    edAlign = (edAlign + 1) % 6;
                    cfg.save();
                    continue;
                }
                if (inside(kESnap, x, y)) { edSnap = !edSnap; continue; }
                if (inside(kESafe, x, y)) { edSafe = !edSafe; continue; }
                if (inside(kEUndo, x, y)) { undo(); continue; }
                if (inside(kEDel, x, y)) {
                    const auto tn = std::chrono::steady_clock::now();
                    if (tn - edDelArm > std::chrono::seconds(4)) { edDelArm = tn; say(L"Cliquez encore pour supprimer « " + cp.name + L" »"); continue; }
                    edDelArm = tn - std::chrono::seconds(10);
                    const std::wstring nm = cp.name;
                    compoTex.erase(compoId(cp));
                    cfg.scenes.erase(std::remove_if(cfg.scenes.begin(), cfg.scenes.end(), [&](const Scene& s) { return s.source == nm; }), cfg.scenes.end());
                    cfg.compos.erase(cfg.compos.begin() + edCompo);
                    cfg.save();
                    syncCompos();
                    edCompo = 0; edSel = -1; edUndo.clear();
                    logEvent(L"Scène composée supprimée : " + nm);
                    if (cfg.compos.empty()) { edView = false; chromeDirty = true; }
                    continue;
                }
                if (inside(kEPvw, x, y)) {
                    const int ci = indexById(cams, compoId(cp));
                    if (ci < 0) { say(L"Scène en préparation, réessayez"); continue; }
                    if (proMode) { pvw = ci; say(cp.name + L" en PREVIEW"); }
                    else if (ci != pgm) { startTransition(ci, cfg.trans, cfg.autoMs); say(cp.name + L" à l'antenne"); }
                    continue;
                }
                if (inside(kEGlobal0, x, y)) { logoOn = !logoOn; continue; }
                if (inside(kEGlobal1, x, y)) { setTitle(!titleOn); continue; }
                if (inside(kEBg, x, y)) { snapshot(); cp.bg = (cp.bg + 1) % kCompoBgCount; cfg.save(); continue; }
                if (inside(kEAdd, x, y)) {
                    const auto names = srcNames();
                    if (names.empty()) { say(L"Aucune source à ajouter"); continue; }
                    std::wstring pick = names[0];
                    for (auto& nm : names) {
                        bool used = false;
                        for (auto& l : cp.layers) used |= l.src == nm;
                        if (!used) { pick = nm; break; }
                    }
                    snapshot();
                    CompoLayer l;
                    l.src = pick; l.x = 480; l.y = 270; l.w = 960; l.h = 540;
                    cp.layers.push_back(l);
                    edSel = int(cp.layers.size()) - 1;
                    cfg.save();
                    continue;
                }
                if (edSel >= 0 && (inside(kEDup, x, y) || inside(kEUp, x, y) || inside(kEDown, x, y) || inside(kERemove, x, y))) {
                    snapshot();
                    if (inside(kEDup, x, y)) {
                        CompoLayer c = cp.layers[size_t(edSel)];
                        c.x += 40; c.y += 40;
                        fixLayer(c);
                        cp.layers.insert(cp.layers.begin() + edSel + 1, c);
                        ++edSel;
                    } else if (inside(kEUp, x, y)) {
                        if (edSel + 1 < int(cp.layers.size())) { std::swap(cp.layers[size_t(edSel)], cp.layers[size_t(edSel + 1)]); ++edSel; } else edUndo.pop_back();
                    } else if (inside(kEDown, x, y)) {
                        if (edSel > 0) { std::swap(cp.layers[size_t(edSel)], cp.layers[size_t(edSel - 1)]); --edSel; } else edUndo.pop_back();
                    } else {
                        cp.layers.erase(cp.layers.begin() + edSel);
                        edSel = -1;
                    }
                    cfg.save();
                    continue;
                }
                bool done = false;
                for (int k = 0; k < kERows && k < int(cp.layers.size()); ++k) {
                    const RECT r = edRow(k);
                    if (!inside(r, x, y)) continue;
                    const int li = int(cp.layers.size()) - 1 - k;
                    edSel = li;
                    if (x > r.right - 44) { snapshot(); cp.layers[size_t(li)].vis = !cp.layers[size_t(li)].vis; cfg.save(); }
                    done = true;
                }
                if (done) continue;
                for (int k = 0; k < 6; ++k)
                    if (inside(edPreset(k), x, y)) {
                        snapshot();
                        cp.layers = compoPreset(k, srcNames());
                        edSel = -1;
                        cfg.save();
                        say(std::wstring(L"Disposition : ") + kPresetNames[k]);
                        done = true;
                    }
                if (done) continue;
                if (edSel >= 0) {
                    CompoLayer& l = cp.layers[size_t(edSel)];
                    if (inside(kESrc, x, y)) {
                        const auto names = srcNames();
                        if (names.empty()) continue;
                        size_t q = 0;
                        while (q < names.size() && names[q] != l.src) ++q;
                        snapshot();
                        l.src = names[q < names.size() ? (q + 1) % names.size() : 0];
                        cfg.save();
                        continue;
                    }
                    for (int f = 0; f < 9; ++f) if (inside(edFieldRect(f), x, y)) { if (edField != f) focusField(f); done = true; }
                    if (done) continue;
                    if (inside(kEVis, x, y)) { snapshot(); l.vis = !l.vis; cfg.save(); continue; }
                    if (inside(kEFull, x, y)) { snapshot(); l.x = l.y = 0; l.w = W; l.h = H; l.ct = l.cb = l.cl = l.cr = 0; cfg.save(); continue; }
                    if (inside(kENoCrop, x, y)) { snapshot(); l.ct = l.cb = l.cl = l.cr = 0; cfg.save(); continue; }
                    if (inside(kEFill, x, y)) {   // rogne la source pour qu'elle remplisse le cadre sans déformation
                        snapshot();
                        const double r = double(l.w) / double(l.h), src = double(W) / double(H);
                        l.ct = l.cb = l.cl = l.cr = 0;
                        if (r < src) l.cl = l.cr = int((W - H * r) / 2);
                        else l.ct = l.cb = int((H - W / r) / 2);
                        cfg.save();
                        continue;
                    }
                }
                if (inside(kECanvas, x, y) || (edSel >= 0 && inside(grow(kECanvas, 12), x, y))) {
                    int hit = 0;
                    if (edSel >= 0)
                        for (int k = 2; k <= 9 && !hit; ++k) {
                            float hx, hy;
                            edHandle(cp.layers[size_t(edSel)], k, hx, hy);
                            if (std::abs(float(x) - hx) <= 10 && std::abs(float(y) - hy) <= 10) hit = k;
                        }
                    const int px = int(std::lround(float(x - kECanvas.left) / sc)), py = int(std::lround(float(y - kECanvas.top) / sc));
                    if (!hit) {
                        int sel = -1;
                        for (int q = int(cp.layers.size()) - 1; q >= 0 && sel < 0; --q) {
                            const CompoLayer& l = cp.layers[size_t(q)];
                            if (l.vis && px >= l.x && px < l.x + l.w && py >= l.y && py < l.y + l.h) sel = q;
                        }
                        edSel = sel;
                        if (sel >= 0) hit = 1;
                    }
                    if (hit) {
                        snapshot();
                        edDrag = hit;
                        edX0 = px;
                        edY0 = py;
                        edStart = cp.layers[size_t(edSel)];
                    }
                }
                continue;
            }
            if (supView) {   // ------------------------------------------------ écran Supervision & calibration
                viewDirty = true;
                if (e.type == Ev::Key && e.code == VK_ESCAPE) { if (calRun) calRun = false; else supView = false; chromeDirty = true; continue; }
                if (e.type != Ev::Down) continue;
                const int x = e.x, y = e.y;
                if (inside(kSBack, x, y)) { supView = false; calRun = false; chromeDirty = true; continue; }
                if (inside(kVExport, x, y)) {
                    const std::wstring dir = widen(knownFolder(FOLDERID_Documents)) + L"\\Zu\\Journaux";
                    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
                    const std::wstring f = dir + L"\\" + cfg.project + L"_" + widen(stamp()) + L".txt";
                    std::ofstream o(f.c_str(), std::ios::trunc);
                    o << "Zu Régie — journal des événements, projet « " << narrow(cfg.project) << " »\n";
                    for (auto it = events.rbegin(); it != events.rend(); ++it) o << narrow(it->t) << "  " << narrow(it->s) << "\n";
                    o << "\nCaméras :\n";
                    for (auto& c : cams) {
                        if (c.media || !c.main) continue;
                        o << narrow(c.name) << " : " << c.stats.width << "x" << c.stats.height << ", " << c.stats.decodeFps << " i/s, " << c.stats.inputMbps
                          << " Mb/s, " << c.stats.transport << "\n";
                        if (auto r = calRes.find(c.id); r != calRes.end())
                            o << "  calibration : latence " << (r->second.latMs >= 0 ? std::to_string(int(r->second.latMs)) + " ms" : std::string("non mesurée")) << ", décalage A/V " << (r->second.avMs != -1 ? std::to_string(int(r->second.avMs)) + " ms" : std::string("non mesuré")) << "\n";
                    }
                    say(o ? L"Journal exporté : Documents\\Zu\\Journaux" : L"Export du journal impossible");
                    continue;
                }
                std::vector<int> camIdx;
                for (int i = 0; i < n; ++i) if (!cams[size_t(i)].media && cams[size_t(i)].main) camIdx.push_back(i);
                if (inside(kVCalCam, x, y) && !calRun && !camIdx.empty()) {
                    size_t k = 0;
                    while (k < camIdx.size() && cams[size_t(camIdx[k])].id != calCam) ++k;
                    calCam = cams[size_t(camIdx[k < camIdx.size() ? (k + 1) % camIdx.size() : 0])].id;
                    continue;
                }
                if (inside(kVCalRun, x, y)) {
                    if (calRun) { calRun = false; say(L"Mesure arrêtée"); continue; }
                    if (indexById(cams, calCam) < 0) { if (camIdx.empty()) { say(L"Aucune caméra à mesurer"); continue; } calCam = cams[size_t(camIdx[0])].id; }
                    calRun = true;
                    calT0 = std::chrono::steady_clock::now();
                    calVid.clear(); calAud.clear(); calLum.clear();
                    calAbove = calAudAbove = false;
                    calFlashNo = -1;
                    calIssued = 0;
                    logEvent(L"Calibration de " + cams[size_t(indexById(cams, calCam))].name + L" : mesure lancée (30 s)");
                    continue;
                }
                if (inside(kVCalApply, x, y)) {
                    const int ci = indexById(cams, calCam);
                    auto r = calRes.find(calCam);
                    if (ci < 0 || r == calRes.end() || r->second.avMs == -1) { say(L"Pas de décalage A/V mesuré pour cette caméra"); continue; }
                    // son en avance sur l'image (décalage négatif) : on le retarde d'autant
                    const int d = std::clamp(int(std::lround(-r->second.avMs)), 0, 500);
                    mixCh(cams[size_t(ci)].name).s.delayMs = d;
                    say(L"Décalage A/V de " + cams[size_t(ci)].name + L" : son retardé de " + std::to_wstring(d) + L" ms (mélangeur)");
                    continue;
                }
                const int r0 = (y - 200) / 40;
                if (y >= 200 && r0 >= 0 && r0 < kVRows && r0 < int(camIdx.size()) && x < 1900) {   // clic sur une ligne : caméra à calibrer
                    if (!calRun) calCam = cams[size_t(camIdx[size_t(r0)])].id;
                }
                continue;
            }
            if (repView) {   // ------------------------------------------------ écran Instant Replay
                if (e.type == Ev::Drop || e.type == Ev::Char) continue;
                double t0, t1;
                repRange(t0, t1);
                const float bw = float(kRBar.right - kRBar.left);
                auto xToT = [&](int x) { return t0 + (t1 - t0) * std::clamp(double(x - kRBar.left) / bw, 0.0, 1.0); };
                auto tToX = [&](double t) { return float(kRBar.left) + float((t - t0) / (t1 - t0)) * bw; };
                if (e.type == Ev::Move) {
                    if (repDrag == 1) repIn = std::min(xToT(e.x), repOut - 0.3);
                    else if (repDrag == 2) repOut = std::max(xToT(e.x), repIn + 0.3);
                    continue;
                }
                if (e.type == Ev::Up) {
                    if (repDrag) { repDrag = 0; loadReplay(cams); }
                    continue;
                }
                if (e.type == Ev::Key) {
                    const UINT k = e.code;
                    if (k == VK_ESCAPE) { repView = false; chromeDirty = true; }
                    else if (k == 'I' && player && player->loaded()) { repIn = std::min(player->position(), repOut - 0.3); loadReplay(cams); }
                    else if (k == 'O' && player && player->loaded()) { repOut = std::max(player->position(), repIn + 0.3); loadReplay(cams); }
                    else if (k == 'M') markNow(cams, pgm);
                    else if (k == VK_SPACE && player) player->paused = !player->paused;
                    else if (k == VK_RETURN) airReplay(cams, pgm);
                    else if (k == VK_BACK) backToLive(cams);
                    else if (k >= '1' && k <= '4') { repSpeed = kRepSpeeds[k - '1']; if (player) player->speed = repSpeed; }
                    continue;
                }
                if (e.type != Ev::Down) continue;
                const int x = e.x, y = e.y;
                if (inside(kSBack, x, y)) { repView = false; chromeDirty = true; continue; }
                bool done = false;
                for (int k = 0; k < 4; ++k) {
                    if (inside(repBackBtn(k), x, y)) { quickReplay(cams, kRepBacks[k], pgm); done = true; }
                    if (inside(repSpeedBtn(k), x, y)) { repSpeed = kRepSpeeds[k]; if (player) player->speed = repSpeed; done = true; }
                }
                if (done) continue;
                if (inside(kRAir, x, y)) { airReplay(cams, pgm); continue; }
                if (inside(kRLive, x, y)) { if (pgm == replayIndex(cams)) backToLive(cams); continue; }
                if (inside(kRBadge, x, y)) { repBadge = !repBadge; continue; }
                if (inside(kRAuto, x, y)) { repAuto = !repAuto; continue; }
                if (inside(kRSave, x, y)) { saveClip(cams); continue; }
                if (inside(kRIn, x, y)) { if (player && player->loaded()) { repIn = std::min(player->position(), repOut - 0.3); loadReplay(cams); } continue; }
                if (inside(kROut, x, y)) { if (player && player->loaded()) { repOut = std::max(player->position(), repIn + 0.3); loadReplay(cams); } continue; }
                if (inside(kRVideo, x, y)) { if (player) player->paused = !player->paused; continue; }
                if (inside(RECT{kRBar.left - 10, kRBar.top - 12, kRBar.right + 10, kRBar.bottom + 12}, x, y)) {
                    if (!player || !player->loaded()) { const double t = xToT(x); repOut = std::min(t1, t + 5); repIn = t; selClip = -1; if (repCam.empty() && firstCamera(cams) >= 0) repCam = cams[size_t(firstCamera(cams))].id; repDrag = 0; loadReplay(cams); continue; }
                    const float xi = tToX(repIn), xo = tToX(repOut);
                    repDrag = std::fabs(float(x) - xi) <= std::fabs(float(x) - xo) ? 1 : 2;
                    if (repDrag == 1) repIn = std::min(xToT(x), repOut - 0.3);
                    else repOut = std::max(xToT(x), repIn + 0.3);
                    continue;
                }
                for (int i = 0; i < int(clips.size()) && i < kClipMax; ++i) {
                    if (!inside(clipRow(i), x, y)) continue;
                    selClip = i;
                    repIn = clips[size_t(i)].in;
                    repOut = clips[size_t(i)].out;
                    loadReplay(cams);
                    if (e.dbl) airReplay(cams, pgm);
                    done = true;
                }
                if (done) continue;
                // couloirs des caméras : choisir la caméra ; clic près d'un repère = extrait autour du repère
                std::vector<int> lanes;
                for (int i = 0; i < n; ++i) if (!cams[size_t(i)].media && cams[size_t(i)].main) lanes.push_back(i);
                const float lh = std::min(40.f, 150.f / float(std::max<size_t>(1, lanes.size())));
                for (size_t l = 0; l < lanes.size(); ++l) {
                    const float ly = 884.f + float(l) * lh;
                    if (y < ly || y >= ly + lh || x < 30 || x > kRLaneX1) continue;
                    const Camera& c = cams[size_t(lanes[l])];
                    const bool changed = repCam != c.id || selClip >= 0;
                    repCam = c.id;
                    selClip = -1;
                    double b1 = Source::replayClock(), b0 = b1 - Source::kReplaySeconds;
                    if (x >= kRLaneX0) {
                        const double t = b0 + (b1 - b0) * double(x - kRLaneX0) / double(kRLaneX1 - kRLaneX0);
                        double best = 1e9, mk = 0;
                        for (double m : repMarks[c.id]) if (std::fabs(m - t) < best) { best = std::fabs(m - t); mk = m; }
                        if (best < 0.8) { repIn = mk - 4; repOut = std::min(b1, mk + 2); }
                        else if (!player || !player->loaded() || repOut <= repIn) { repIn = t; repOut = std::min(b1, t + 5); }
                    } else if (repOut <= repIn) { repOut = b1; repIn = b1 - 10; }
                    if (changed || x >= kRLaneX0) loadReplay(cams);
                    break;
                }
                continue;
            }
            if (macView) {   // ------------------------------------------------ écran Macros & raccourcis
                if (e.type == Ev::Drop || e.type == Ev::Move || e.type == Ev::Up) continue;
                if (cfg.macros.empty()) cfg.defaultMacros();
                selMac = std::clamp(selMac, 0, int(cfg.macros.size()) - 1);
                MacroDef& mac = cfg.macros[size_t(selMac)];
                if (e.type == Ev::Char) {
                    if (focus != 90) continue;
                    std::wstring& s = mac.name;
                    if (e.code == 8) { if (!s.empty()) s.pop_back(); }
                    else if (e.code == 13 || e.code == 27 || e.code == 9) { if (s.empty()) s = L"MACRO " + std::to_wstring(selMac + 1); focus = 0; cfg.save(); }
                    else if (e.code >= 32 && s.size() < 24) s.push_back(wchar_t(towupper(wchar_t(e.code))));
                    continue;
                }
                if (e.type == Ev::Key) {
                    if (focus) continue;
                    if (e.code == VK_ESCAPE) { if (macRun >= 0) stopMacro(); else { macView = false; chromeDirty = true; } }
                    else if ((e.code >= VK_F1 && e.code <= VK_F4) || e.code == VK_F12) {
                        const int fk = int(e.code - VK_F1) + 1;
                        for (size_t m = 0; m < cfg.macros.size(); ++m) if (cfg.macros[m].key == fk) { runMacro(int(m)); break; }
                    }
                    continue;
                }
                if (e.type != Ev::Down) continue;
                const int x = e.x, y = e.y;
                if (focus) { if (mac.name.empty()) mac.name = L"MACRO " + std::to_wstring(selMac + 1); focus = 0; cfg.save(); }
                if (inside(kSBack, x, y)) { macView = false; chromeDirty = true; continue; }
                if (inside(kKTest, x, y)) { if (macRun >= 0) stopMacro(); else runMacro(selMac); continue; }
                if (inside(kKSave, x, y)) { cfg.save(); say(L"Macros enregistrées dans le projet « " + cfg.project + L" »"); continue; }
                bool done = false;
                for (int i = 0; i < int(cfg.macros.size()) && i < kMacMax; ++i)
                    if (inside(macRow(i), x, y)) { selMac = i; done = true; if (e.dbl) runMacro(i); }
                if (done) continue;
                if (inside(kKNew, x, y)) {
                    if (cfg.macros.size() >= size_t(kMacMax)) { say(L"12 macros au plus"); continue; }
                    cfg.macros.push_back({L"", 0, {{1, L"", 1, 0}}});   // nom vide : saisi tout de suite
                    selMac = int(cfg.macros.size()) - 1;
                    focus = 90;
                    cfg.save();
                    continue;
                }
                if (inside(kKName, x, y)) { focus = 90; continue; }
                if (inside(kKDelMac, x, y)) {
                    if (macRun >= 0) stopMacro();
                    cfg.macros.erase(cfg.macros.begin() + selMac);
                    if (cfg.macros.empty()) cfg.defaultMacros();
                    selMac = std::max(0, selMac - 1);
                    cfg.save();
                    continue;
                }
                if (inside(kKKey, x, y)) {   // touche : aucune -> F1 -> F2 -> F3 -> F4 -> F12 -> aucune (une seule macro par touche)
                    static const int keys[6] = {0, 1, 2, 3, 4, 12};
                    int i = 0;
                    while (i < 6 && keys[i] != mac.key) ++i;
                    mac.key = keys[(i + 1) % 6];
                    for (auto& o : cfg.macros) if (&o != &mac && o.key == mac.key && mac.key) o.key = 0;
                    cfg.save();
                    continue;
                }
                // étapes
                std::vector<std::wstring> srcNames, mediaNames;
                for (auto& c : cams) { srcNames.push_back(c.name); if (c.media && c.video) mediaNames.push_back(c.name); }
                auto cycle = [](const std::vector<std::wstring>& list, const std::wstring& cur) {   // "" -> 1er -> ... -> ""
                    if (list.empty()) return std::wstring();
                    auto it = std::find(list.begin(), list.end(), cur);
                    if (cur.empty()) return list[0];
                    if (it == list.end() || it + 1 == list.end()) return std::wstring();
                    return *(it + 1);
                };
                const int ns = int(mac.steps.size());
                for (int i = 0; i < ns && i < kStepMax; ++i) {
                    if (!inside(stepRow(i), x, y)) continue;
                    done = true;
                    MacroStep& s = mac.steps[size_t(i)];
                    if (inside(stepDel(i), x, y)) { mac.steps.erase(mac.steps.begin() + i); break; }
                    if (inside(stepNum(i), x, y)) { if (i > 0) std::swap(mac.steps[size_t(i)], mac.steps[size_t(i - 1)]); break; }
                    if (inside(stepBadge(i), x, y)) {   // type suivant, valeurs par défaut
                        s.type = (s.type + 1) % 10;
                        s.arg.clear();
                        s.val = s.type == 3 ? 0.f : s.type == 8 ? 2.f : 1.f;
                        s.dur = s.type == 3 ? 2.f : 0.f;
                        break;
                    }
                    if (inside(stepVal(i), x, y)) {
                        if (s.type == 3) {   // niveau et durée du fondu
                            static const float lv[6] = {0, -6, -12, -20, -60, 0};
                            static const float du[6] = {0, 2, 2, 3, 3, 2};
                            int k = 0;
                            while (k < 6 && !(lv[k] == s.val && du[k] == s.dur)) ++k;
                            k = (k + 1) % 6;
                            s.val = lv[k];
                            s.dur = du[k];
                        } else if (s.type == 8) {
                            static const float w[9] = {1, 2, 3, 5, 10, 15, 30, 60, -1};
                            int k = 0;
                            while (k < 9 && w[k] != s.val) ++k;
                            s.val = w[(k + 1) % 9];
                        }
                        break;
                    }
                    // description : la cible ou le sens de l'action
                    switch (s.type) {
                    case 0: case 1: s.arg = cycle(srcNames, s.arg); break;
                    case 2: s.arg = cycle(mediaNames, s.arg); break;
                    case 3: {
                        std::vector<std::wstring> ids;
                        for (auto& m : mixer.inputs) ids.push_back(widen(m->id));
                        s.arg = cycle(ids, s.arg);
                        break;
                    }
                    case 5: {
                        std::vector<std::wstring> names;
                        for (auto& t : cfg.titles) names.push_back(t.name);
                        if (s.val <= 0) { s.val = 1; s.arg.clear(); }
                        else if (s.arg.empty() && !names.empty()) s.arg = names[0];
                        else {
                            auto it = std::find(names.begin(), names.end(), s.arg);
                            if (it == names.end() || it + 1 == names.end()) { s.val = 0; s.arg.clear(); }
                            else s.arg = *(it + 1);
                        }
                        break;
                    }
                    case 8: s.val = s.val < 0 ? 2.f : -1.f; break;
                    default: s.val = s.val > 0 ? 0.f : 1.f; break;
                    }
                    break;
                }
                if (done) { cfg.save(); continue; }
                const RECT addR{372, 196 + std::min(ns, kStepMax) * 62 + 8, 640, 196 + std::min(ns, kStepMax) * 62 + 54};
                if (inside(addR, x, y)) {
                    if (ns >= kStepMax) say(L"12 actions au plus par macro");
                    else { mac.steps.push_back({8, L"", 2, 0}); cfg.save(); }
                    continue;
                }
                continue;
            }
            if (titView) {   // ------------------------------------------------ écran Titres & habillage
                if (e.type == Ev::Drop || e.type == Ev::Move || e.type == Ev::Up) continue;
                if (e.type == Ev::Char) {
                    std::wstring* s = focusText();
                    if (!s) continue;
                    if (e.code == 8) { if (!s->empty()) s->pop_back(); }
                    else if (e.code == 22) { const std::wstring c = clipboardText(); for (wchar_t ch : c) if (ch >= 32 && s->size() < 60) s->push_back(ch); }
                    else if (e.code == 13 || e.code == 27 || e.code == 9) { focus = 0; cfg.save(); }
                    else if (e.code >= 32 && s->size() < 60) s->push_back(wchar_t(e.code));
                    titleDirty = true;
                    continue;
                }
                if (e.type == Ev::Key) {
                    if (focus) continue;
                    if (e.code == VK_ESCAPE) { titView = false; chromeDirty = true; }
                    else if (e.code == 'T' && e.ctrl) setTitle(!titleOn);
                    continue;
                }
                if (e.type != Ev::Down) continue;
                const int x = e.x, y = e.y;
                if (focus) { focus = 0; cfg.save(); }
                auto changed = [&] { cfg.save(); titleDirty = true; };
                if (inside(kSBack, x, y)) { titView = false; chromeDirty = true; continue; }
                if (inside(kTAir, x, y)) { setTitle(!titleOn); continue; }
                if (inside(kTPvw, x, y)) {
                    if (cfg.pro) { pendingTitle = 1; say(L"Le titre entrera à l'antenne avec la PREVIEW (CUT / AUTO)"); }
                    else say(L"Mode Simple : pas de PREVIEW, utilisez « Afficher à l'antenne »");
                    continue;
                }
                if (inside(kTExport, x, y)) {
                    const std::wstring p = tDir() + L"\\" + (cfg.project.empty() ? std::wstring(L"Titres") : cfg.project) + L".zutitle";
                    std::ofstream f(p.c_str(), std::ios::binary);
                    titleKeys(f);
                    say(f ? L"Modèle exporté : Documents\\Zu\\Titres\\" + p.substr(p.find_last_of(L'\\') + 1) : L"Export impossible");
                    continue;
                }
                if (inside(kTImport, x, y)) {
                    const std::wstring f = pickFile(hwnd, L"Modèle de titres Zu (*.zutitle)\0*.zutitle\0Tous les fichiers\0*.*\0", L"Importer un modèle de titres");
                    if (!f.empty()) { importTitleModel(f); say(L"Modèle importé"); }
                    continue;
                }
                if (inside(kTCsv, x, y)) {
                    const std::wstring f = pickFile(hwnd, L"Tableau CSV (nom ; fonction)\0*.csv;*.txt\0Tous les fichiers\0*.*\0", L"Importer des titres (CSV)");
                    if (!f.empty()) importCsv(f);
                    continue;
                }
                if (inside(kTAddRow, x, y)) {
                    if (cfg.titles.size() < size_t(kTRows)) { cfg.titles.push_back({L"Nom", L"Fonction"}); cfg.save(); }
                    else say(L"5 lignes au plus ici (importez un CSV pour en remplacer la liste)");
                    continue;
                }
                bool done = false;
                for (int k = 0; k < 6; ++k)
                    if (inside(tplTile(k), x, y)) { cfg.tStyle = k; changed(); prevT0 = std::chrono::steady_clock::now(); done = true; }
                if (done) continue;
                if (inside(kTPlay, x, y)) { prevT0 = std::chrono::steady_clock::now(); titleDirty = true; continue; }
                for (int i = 0; i < int(cfg.titles.size()) && i < kTRows; ++i) {
                    if (inside(tdName(i), x, y)) { focus = 10 + i * 2; done = true; }
                    else if (inside(tdRole(i), x, y)) { focus = 11 + i * 2; done = true; }
                    else if (inside(tdPvw(i), x, y) || inside(tdAir(i), x, y)) {
                        cfg.titleName = cfg.titles[size_t(i)].name;
                        cfg.titleRole = cfg.titles[size_t(i)].role;
                        changed();
                        if (inside(tdAir(i), x, y)) { titleOn = false; titleA = 0; setTitle(true); }
                        else prevT0 = std::chrono::steady_clock::now();
                        done = true;
                    }
                }
                if (done) continue;
                // style
                auto step = [&](const RECT& r, int& v, int d, int lo, int hi) {
                    if (x < (r.left + r.right) / 2) v -= d; else v += d;
                    v = std::clamp(v, lo, hi);
                    changed();
                };
                if (inside(kTNameSz, x, y)) { step(kTNameSz, cfg.tNameSz, 4, 24, 160); continue; }
                if (inside(kTRoleSz, x, y)) { step(kTRoleSz, cfg.tRoleSz, 2, 16, 120); continue; }
                for (int k = 0; k < 5; ++k) if (inside(tSwatch(k), x, y)) { cfg.tColor = k; changed(); done = true; }
                if (done) continue;
                if (inside(kTBgBtn, x, y)) { static const int v[] = {100, 88, 75, 60, 40, 0}; int i = 0; while (i < 6 && v[i] != cfg.tBg) ++i; cfg.tBg = v[(i + 1) % 6]; changed(); continue; }
                if (inside(kTPosBtn, x, y)) { cfg.tPos = (cfg.tPos + 1) % 3; changed(); continue; }
                if (inside(kTAnimBtn, x, y)) { cfg.tAnim = (cfg.tAnim + 1) % 3; changed(); prevT0 = std::chrono::steady_clock::now(); continue; }
                if (inside(kTHoldBtn, x, y)) { static const int v[] = {0, 5, 8, 15, 30}; int i = 0; while (i < 5 && v[i] != cfg.holdS) ++i; cfg.holdS = v[(i + 1) % 5]; changed(); continue; }
                if (cfg.tStyle == 4 && inside(kTCountBtn, x, y)) {
                    static const int v[] = {60, 120, 300, 600, 900, 1800, 3600};
                    int i = 0; while (i < 7 && v[i] != cfg.tCount) ++i;
                    cfg.tCount = v[(i + 1) % 7]; changed(); continue;
                }
                if (inside(kTName, x, y)) { focus = 1; continue; }
                if (inside(kTRole, x, y)) { focus = 2; continue; }
                continue;
            }
            if (medView) {   // ------------------------------------------------ écran Médias & playlists
                if (e.type == Ev::Drop) { if (!addMediaFile(gpu, reg, e.file)) say(L"Média illisible"); continue; }
                if (e.type == Ev::Char || e.type == Ev::Move || e.type == Ev::Up) continue;
                const int si = indexById(cams, selMed);
                VideoFileSource* sv = si >= 0 ? cams[size_t(si)].video : nullptr;
                if (e.type == Ev::Key) {
                    if (e.code == VK_ESCAPE) { medView = false; chromeDirty = true; }
                    else if (e.code == VK_SPACE && sv) { if (sv->paused() || sv->ended()) sv->play(); else sv->pause(); }
                    else if (e.code == VK_LEFT && sv) sv->seek(sv->positionS() - 5);
                    else if (e.code == VK_RIGHT && sv) sv->seek(sv->positionS() + 5);
                    continue;
                }
                if (e.type != Ev::Down) continue;
                const int x = e.x, y = e.y;
                if (inside(kSBack, x, y)) { medView = false; chromeDirty = true; continue; }
                if (inside(kDImport, x, y)) { addMediaDialog(); continue; }
                bool done = false;
                for (int k = 0; k < 4; ++k) if (inside(medFilterBtn(k), x, y)) { medFilter = k; done = true; }
                if (done) continue;
                const auto lib = medList(cams);
                for (int t = 0; t < int(lib.size()) && t < 8; ++t)
                    if (inside(medTile(t), x, y)) {
                        selMed = cams[size_t(lib[size_t(t)])].id;
                        if (e.dbl && std::find(cfg.playlist.begin(), cfg.playlist.end(), cams[size_t(lib[size_t(t)])].path) == cfg.playlist.end()) {
                            cfg.playlist.push_back(cams[size_t(lib[size_t(t)])].path);   // double-clic : ajouté à la playlist
                            cfg.save();
                        }
                        done = true;
                    }
                if (done) continue;
                // lecteur
                if (sv) {
                    if (inside(RECT{kDBar.left, kDBar.top - 8, kDBar.right, kDBar.bottom + 8}, x, y) && sv->durationS() > 0) {
                        sv->seek(sv->durationS() * double(x - kDBar.left) / double(kDBar.right - kDBar.left));
                        continue;
                    }
                    if (inside(medBtn(0), x, y)) { sv->seek(0); continue; }
                    if (inside(medBtn(1), x, y)) { sv->seek(sv->positionS() - 10); continue; }
                    if (inside(medBtn(2), x, y)) { if (sv->paused() || sv->ended()) sv->play(); else sv->pause(); continue; }
                    if (inside(medBtn(3), x, y)) { sv->seek(sv->positionS() + 10); continue; }
                }
                if (inside(medBtn(4), x, y)) {   // élément suivant de la playlist
                    if (!playItem(cams, plIdx + 1)) say(L"Fin de la playlist");
                    continue;
                }
                if (si >= 0 && inside(kDLaunch, x, y)) {
                    const auto it = std::find(cfg.playlist.begin(), cfg.playlist.end(), cams[size_t(si)].path);
                    if (it != cfg.playlist.end()) playItem(cams, int(it - cfg.playlist.begin()));
                    else {
                        if (sv) { sv->loop = true; sv->play(); }
                        plIdx = -1;
                        startTransition(si, cfg.trans, cfg.autoMs);
                    }
                    continue;
                }
                // playlist
                for (int k = 0; k < int(cfg.playlist.size()) && k < kPlMax; ++k) {
                    const RECT r = plRow(k);
                    if (!inside(r, x, y)) continue;
                    done = true;
                    if (x >= r.right - 40) {   // ✕ : retirer
                        cfg.playlist.erase(cfg.playlist.begin() + k);
                        if (plIdx == k) plIdx = -1; else if (plIdx > k) --plIdx;
                    } else if (x <= r.left + 34 && k > 0) {   // ↑ : monter
                        std::swap(cfg.playlist[size_t(k)], cfg.playlist[size_t(k - 1)]);
                    } else {
                        const int i = indexByPath(cams, cfg.playlist[size_t(k)]);
                        if (i >= 0) selMed = cams[size_t(i)].id;
                        if (e.dbl) playItem(cams, k);
                    }
                    cfg.save();
                }
                if (done) continue;
                const RECT addRowR = plRow(std::min<int>(int(cfg.playlist.size()), kPlMax));
                if (inside(addRowR, x, y)) {
                    if (si >= 0 && std::find(cfg.playlist.begin(), cfg.playlist.end(), cams[size_t(si)].path) == cfg.playlist.end()) { cfg.playlist.push_back(cams[size_t(si)].path); cfg.save(); }
                    else say(si < 0 ? L"Choisissez d'abord un média à gauche" : L"Ce média est déjà dans la playlist");
                    continue;
                }
                if (inside(plOpt(0), x, y)) { cfg.plAuto = !cfg.plAuto; cfg.save(); continue; }
                if (inside(plOpt(1), x, y)) { cfg.plLoop = !cfg.plLoop; cfg.save(); continue; }
                if (inside(kDPlEnd, x, y)) {   // rester sur le dernier -> chaque caméra -> rester
                    std::vector<std::wstring> names;
                    for (auto& c : cams) if (!c.media) names.push_back(c.name);
                    auto it = std::find(names.begin(), names.end(), cfg.plEnd);
                    cfg.plEnd = names.empty() ? L"" : it == names.end() ? names[0] : (it + 1 == names.end() ? L"" : *(it + 1));
                    cfg.save();
                    continue;
                }
                if (inside(kDSound, x, y) && si >= 0 && cams[size_t(si)].video && cams[size_t(si)].video->hasAudio()) {
                    MixerInput& mi = mediaCh(cams[size_t(si)]);
                    mi.s.follow = !mi.s.follow;
                    saveMix();
                    continue;
                }
                continue;
            }
            if (mixView) {   // ------------------------------------------------ écran Mélangeur audio
                if (e.type == Ev::Drop || e.type == Ev::Char) continue;
                if (e.type == Ev::Key) { if (e.code == VK_ESCAPE) { mixView = false; chromeDirty = true; } continue; }
                if (e.type == Ev::Move || e.type == Ev::Up) {
                    if (mixDrag) mixDragTo(e.x, e.y);
                    if (e.type == Ev::Up && mixDrag) { mixDrag = 0; saveMix(); }
                    continue;
                }
                if (e.type != Ev::Down) continue;
                const int x = e.x, y = e.y;
                const auto strips = mixStrips(cams);
                MixerInput* sel = mixer.find(selMix);
                if (!sel && !strips.empty()) sel = strips[0];
                if (inside(kSBack, x, y)) { mixView = false; chromeDirty = true; continue; }
                if (inside(kMConsole, x, y)) { cfg.afv = false; cfg.save(); continue; }
                if (inside(kMAfv, x, y)) { cfg.afv = true; cfg.save(); continue; }
                bool done = false;
                for (size_t k = 0; k < strips.size() && !done; ++k) {
                    const RECT r = mixStrip(int(k));
                    if (!inside(r, x, y)) continue;
                    MixerInput* m = strips[k];
                    done = true;
                    selMix = m->id;
                    if (y >= r.bottom - 58) {
                        if (x < r.left + 55) m->s.mute = !m->s.mute;
                        else { const bool on = !m->s.solo; for (auto& o : mixer.inputs) o->s.solo = false; m->s.solo = on; }
                        saveMix();
                    } else if (y >= kMFadTop - 12 && y <= kMFadBot + 12 && x >= r.left + 48) {
                        if (e.dbl) { m->s.fader = 0; saveMix(); }
                        else { mixDrag = 1; mixDragId = m->id; mixDragTo(x, y); }
                    }
                }
                if (done) continue;
                // bus
                if (inside(kMPgm, x, y)) {
                    if (y >= kMPgm.bottom - 50) mixer.pgm.mute = !mixer.pgm.mute;
                    else if (e.dbl) mixer.pgm.fader = 0;
                    else if (x >= kMPgm.left + 60) { mixDrag = 2; mixDragTo(x, y); }
                    saveMix();
                    continue;
                }
                if (inside(kMCasque, x, y)) {
                    if (y >= kMCasque.bottom - 50) mixer.casque.mute = !mixer.casque.mute;
                    else if (e.dbl) mixer.casque.fader = 0;
                    else if (x >= kMCasque.left + 60) { mixDrag = 3; mixDragTo(x, y); }
                    saveMix();
                    continue;
                }
                if (!sel) continue;
                // détail de la voie choisie
                for (int k = 0; k < 3; ++k)
                    if (inside(mixSlider(k), x, y)) {
                        if (e.dbl) { if (k == 0) sel->s.gain = 0; else if (k == 1) sel->s.delayMs = 0; else sel->s.pan = 0; saveMix(); }
                        else { mixDrag = 4 + k; mixDragId = sel->id; mixDragTo(x, y); }
                        done = true;
                    }
                if (done) continue;
                if (inside(kMHpf, x, y)) { sel->s.hpf = !sel->s.hpf; saveMix(); continue; }
                if (inside(kMGate, x, y)) { sel->s.gate = !sel->s.gate; saveMix(); continue; }
                if (inside(kMEq, x, y)) {   // point le plus proche
                    int best = 0;
                    for (int b = 1; b < 4; ++b) if (std::fabs(eqX(kEqFreq[b]) - float(x)) < std::fabs(eqX(kEqFreq[best]) - float(x))) best = b;
                    if (e.dbl) { sel->s.eq[best] = 0; saveMix(); }
                    else { mixDrag = 7; mixDragId = sel->id; mixBand = best; mixDragTo(x, y); }
                    continue;
                }
                auto cycle = [](float v, const float* list, size_t n) {
                    for (size_t i = 0; i < n; ++i) if (std::fabs(list[i] - v) < 0.01f) return list[(i + 1) % n];
                    return list[0];
                };
                if (inside(mixComp(0), x, y)) sel->s.compThr = cycle(sel->s.compThr, kCompThr, std::size(kCompThr));
                else if (inside(mixComp(1), x, y)) sel->s.compRatio = cycle(sel->s.compRatio, kCompRatio, std::size(kCompRatio));
                else if (inside(mixComp(2), x, y)) sel->s.compAtk = cycle(sel->s.compAtk, kCompAtk, std::size(kCompAtk));
                else if (inside(mixComp(3), x, y)) sel->s.compRel = cycle(sel->s.compRel, kCompRel, std::size(kCompRel));
                else if (inside(kMRoutePgm, x, y)) sel->s.toPgm = !sel->s.toPgm;
                else if (inside(kMRouteCasque, x, y)) sel->s.toCasque = !sel->s.toCasque;
                else if (inside(kMReset, x, y)) {
                    const bool mute = sel->s.mute;
                    sel->s = ChannelSettings{};
                    sel->s.mute = mute;
                    if (sel->id == "PC") sel->s.toCasque = false;
                    say(sel->label + L" : réglages remis à zéro");
                } else continue;
                saveMix();
                continue;
            }
            if (outView) {   // ------------------------------------------------ écran Sorties
                if (e.type == Ev::Drop) continue;
                if (e.type == Ev::Char) {
                    if (focus < 70 || focus >= 70 + 2 * int(cfg.dests.size())) continue;
                    Dest& d = cfg.dests[size_t(focus - 70) / 2];
                    const bool isKey = (focus - 70) % 2 == 1;
                    std::string s = isKey ? d.key : d.url;
                    if (e.code == 8) { if (!s.empty()) s.pop_back(); }
                    else if (e.code == 22) s += narrow(clipboardText());   // Ctrl+V
                    else if (e.code == 13 || e.code == 27 || e.code == 9) { focus = 0; cfg.save(); continue; }
                    else if (e.code >= 32 && e.code < 127 && s.size() < 300) s.push_back(char(e.code));
                    else continue;
                    (isKey ? d.key : d.url) = s;
                    cfg.save();
                    continue;
                }
                if (e.type == Ev::Key) {
                    if (!focus && e.code == VK_ESCAPE) { outView = false; chromeDirty = true; }
                    else if (!focus && e.code == 'R' && e.ctrl) toggleRec();
                    continue;
                }
                if (e.type != Ev::Down) continue;
                const int x = e.x, y = e.y;
                if (focus) cfg.save();
                focus = 0;
                if (inside(kSBack, x, y)) { outView = false; chromeDirty = true; continue; }
                bool done = false;
                for (size_t i = 0; i < cfg.dests.size() && i < 3 && !done; ++i) {
                    const int k = int(i);
                    if (inside(destCheck(k), x, y)) { cfg.dests[i].on = !cfg.dests[i].on; cfg.save(); done = true; }
                    else if (inside(destMain(k), x, y)) { if (live[i]) stopDest(i); else startDest(i); done = true; }
                    else if (live[i] && liveSt[i].state == LiveStatus::Waiting && inside(destForce(k), x, y)) { live[i]->retryNow(); done = true; }
                    else if (inside(destUrl(k), x, y)) { focus = 70 + 2 * k; done = true; }
                    else if (inside(destKey(k), x, y)) { focus = 71 + 2 * k; done = true; }
                    else if (inside(destReplace(k), x, y)) {
                        cfg.dests[i].key = narrow(clipboardText());   // « Remplacer » : prend la clé copiée
                        if (cfg.dests[i].key.empty()) focus = 71 + 2 * k;
                        else say(cfg.dests[i].name + L" : clé remplacée par celle du presse-papiers");
                        cfg.save();
                        done = true;
                    }
                    if (done && live[i] && (focus == 70 + 2 * k || focus == 71 + 2 * k)) say(L"Modification prise en compte au prochain départ de " + cfg.dests[i].name);
                }
                if (done) continue;
                if (inside(kOAll, x, y)) { if (liveCount()) stopLive(); else startLive(); }
                else if (inside(kORecBtn, x, y)) toggleRec();
                else if (inside(recCard(1), x, y)) {
                    if (rec.active()) say(L"ISO : modifiable entre deux enregistrements");
                    else { cfg.iso = !cfg.iso; cfg.save(); }
                }
                else if (inside(recCard(2), x, y)) say(L"Clean feed (sans logo ni titres) : prochaine version");
                else if (inside(kORelay, x, y)) say(L"Relais (serveur intermédiaire qui redistribue) : prochaine version");
                else if (inside(kOOpen, x, y)) ShellExecuteW(nullptr, L"open", widen(opt.outDir).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                else if (inside(kOScreen, x, y)) say(GetSystemMetrics(SM_CMONITORS) > 1 ? L"Sortie plein écran : activez-la avec F11 (prochaine version)" : L"Aucun 2e écran détecté : branchez un projecteur ou un écran");
                else if (inside(kOMonitor, x, y)) say(L"Flux moniteur : arrive avec le mode MONITOR");
                else {
                    for (size_t r = 0; r < history.size() && r < 6; ++r)
                        if (inside(histRow(int(r)), x, y))
                            ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"/select,\"" + history[r].path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
                }
                continue;
            }
            if (srcView) {   // ------------------------------------------------ écran Sources
                if (e.type == Ev::Drop) { if (!addMediaFile(gpu, reg, e.file)) say(L"Média illisible"); continue; }
                if (e.type == Ev::Char) {
                    std::wstring* s = focus == 50 ? &pendLabel : focus == 51 ? &selLabel : nullptr;
                    if (!s) continue;
                    if (e.code == 8) { if (!s->empty()) s->pop_back(); }
                    else if (e.code == 13 && focus == 50) { acceptPending(); continue; }
                    else if (e.code == 13 || e.code == 27 || e.code == 9) { focus = 0; continue; }
                    else if (e.code >= 32 && s->size() < 24) s->push_back(wchar_t(e.code));
                    if (focus == 51) editSel([&](Device& d) { d.label = selLabel; });
                    continue;
                }
                if (e.type == Ev::Key) {
                    if (!focus && e.code == VK_ESCAPE) { srcView = false; chromeDirty = true; }
                    else if (!focus && e.code == 'R' && e.ctrl) toggleRec();
                    continue;
                }
                if (e.type != Ev::Down) continue;
                const int x = e.x, y = e.y;
                const int before = focus;
                focus = 0;
                if (inside(kSBack, x, y)) { srcView = false; chromeDirty = true; continue; }
                bool done = false;
                for (int k = 0; k < 15 && !done; ++k) {
                    if (!inside(addRow(k), x, y)) continue;
                    done = true;
                    if (k == 9 || k == 10) addMediaDialog();
                    else if (k == 0) say(L"Dans Zu Camera : scanner le QR, choisir cette régie ou saisir le code " + pairCode);
                    else if (k == 5) say(L"Flux SRT entrant : appel vers " + widen(ip) + L", port 7401, streamid #!::r=zu/<nom>/main");
                    else say(std::wstring(kAddKinds[k]) + L" : prochaine version");
                }
                if (done) continue;
                if (!pend.key.empty()) {
                    if (inside(kSReqName, x, y)) { focus = 50; continue; }
                    if (inside(kSAccept, x, y)) { acceptPending(); continue; }
                    if (inside(kSRefuse, x, y)) { refusePending(); continue; }
                }
                for (size_t r = 0; r < srcRows.size() && r < 8 && !done; ++r) {
                    const int i = srcRows[r];
                    if (inside(camBtn(int(r)), x, y)) {
                        done = true;
                        const auto& c = cams[size_t(i)];
                        if (c.main && c.main->isConnected()) srcSel = c.id;
                        else revoke(i);
                    } else if (inside(camRow(int(r)), x, y)) { done = true; srcSel = cams[size_t(i)].id; }
                }
                if (done || selIdx < 0) continue;
                if (inside(kSrcName, x, y)) { focus = selKnown ? 51 : 0; if (!selKnown) say(L"Caméra non appairée : acceptez-la d'abord"); continue; }
                if (inside(kSRes, x, y)) {
                    int k = 0;
                    while (k < 3 && kHeights[k] != selDev.height) ++k;
                    editSel([&](Device& d) { d.height = kHeights[(k + 1) % 3]; });
                } else if (inside(kSFps, x, y)) {
                    editSel([&](Device& d) { d.fps = d.fps == 25 ? 30 : 25; if (!d.height) d.height = 1080; });
                } else if (inside(kSCodec, x, y)) {
                    say(L"HEVC : prochaine version (H.264 décodé par le GPU)");
                } else if (inside(kSBr, x, y)) {
                    int k = 0;
                    while (k < 6 && kRates[k] != selDev.kbps) ++k;
                    editSel([&](Device& d) { d.kbps = kRates[(k + 1) % 6]; if (!d.height) d.height = 1080; });
                } else if (inside(kSFreeze, x, y)) {
                    int k = 0;
                    while (k < 4 && kFreezes[k] != selDev.freezeMs) ++k;
                    editSel([&](Device& d) { d.freezeMs = kFreezes[(k + 1) % 4]; });
                } else if (inside(kSFall, x, y)) {
                    std::vector<std::wstring> opts{L""};   // « rester figé », puis les autres sources
                    for (int i = 0; i < n; ++i) if (i != selIdx) opts.push_back(cams[size_t(i)].name);
                    size_t k = 0;
                    while (k < opts.size() && opts[k] != selDev.fallback) ++k;
                    editSel([&](Device& d) { d.fallback = opts[(k + 1) % opts.size()]; });
                } else if (inside(kSRevoke, x, y)) {
                    if (selKnown) revoke(selIdx);
                } else if (before) {
                    chromeDirty = true;
                }
                continue;
            }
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
                else if (k == 'M') markNow(cams, pgm);
                else if (k == 'E' && !e.ctrl) openEditor(cams, proMode ? pvw : pgm);
                else if (k == VK_SPACE && proMode) cut();
                else if (k == VK_RETURN && proMode) autoPvw();
                else if (k == VK_ESCAPE && macRun >= 0) stopMacro();
                else if ((k >= VK_F1 && k <= VK_F4) || k == VK_F12) {
                    const int fk = int(k - VK_F1) + 1;
                    for (size_t m = 0; m < cfg.macros.size(); ++m) if (cfg.macros[m].key == fk) { runMacro(int(m)); break; }
                }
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
                if (fsMenu) {   // menu « Plein écran » ouvert : un clic choisit ou ferme
                    fsMenu = false;
                    chromeDirty = true;
                    if (inside(fsMenuRect(0), x, y)) openOutput(outPgm, OutputWindow::Program, false);
                    else if (inside(fsMenuRect(1), x, y)) openOutput(outMv, OutputWindow::Multiview, false);
                    else if (inside(fsMenuRect(2), x, y)) openOutput(outPgm, OutputWindow::Program, true);
                    else if (inside(fsMenuRect(3), x, y)) toggleFullscreen(hwnd);
                    continue;
                }
                if (inside(kHomeBtn, x, y)) { goHome(); if (home) break; continue; }
                if (inside(kSrcBtn, x, y)) { srcView = true; focus = 0; chromeDirty = true; continue; }
                if (inside(kMedBtn, x, y)) { medView = true; focus = 0; chromeDirty = true; continue; }
                if (inside(kTitBtn, x, y)) { titView = true; focus = 0; chromeDirty = true; titleDirty = true; continue; }
                if (inside(kMacBtn, x, y)) { macView = true; focus = 0; chromeDirty = true; continue; }
                if (inside(kRepBtn, x, y)) { repView = true; focus = 0; chromeDirty = true; continue; }
                if (inside(kSetBtn, x, y)) { setView = true; setSec = 0; focus = 0; checkFirewall(); continue; }
                if ((!cfg.pro && inside(kSupBtn, x, y)) || (cfg.pro && inside(RECT{1692, 0, 1906, 60}, x, y))) { supView = true; focus = 0; chromeDirty = true; continue; }
                if (cfg.pro && inside(RECT{1556, 12, 1686, 48}, x, y)) { outView = true; focus = 0; chromeDirty = true; scanHistory(); continue; }
                if (inside(kModeSimple, x, y)) { cfg.pro = false; cfg.save(); continue; }
                if (inside(kModePro, x, y)) { cfg.pro = true; cfg.save(); continue; }
                if (inside(kProject, x, y)) { focus = 3; continue; }
                if (proMode && inside(kPFull, x, y)) { fsMenu = true; continue; }
                if (!proMode) {
                    int ins = -1;
                    for (int k = 0; k < 6; ++k) if (inside(simpleInsert(k), x, y)) ins = k;
                    if (ins == 0) { srcView = true; focus = 0; chromeDirty = true; continue; }
                    if (ins >= 1 && ins <= 3) { addTyped(ins == 1 ? 0 : ins == 2 ? 1 : 2); continue; }
                    if (ins == 4) { titView = true; focus = 0; chromeDirty = true; titleDirty = true; continue; }
                    if (ins == 5) { fsMenu = true; continue; }
                    if (adjIdx >= 0 && inside(kAdjCard, x, y)) {
                        const Camera& c = cams[size_t(adjIdx)];
                        if (inside(kAdjClose, x, y)) { adjPath.clear(); chromeDirty = true; }
                        else if (c.video && inside(grow(kAdjBar, 10), x, y))
                            c.video->seek(std::clamp(double(x - kAdjBar.left) / double(kAdjBar.right - kAdjBar.left), 0.0, 1.0) * c.video->durationS());
                        else if (c.video && inside(kAdjStart, x, y)) { c.video->seek(0); c.video->play(); }
                        else if (c.video && inside(kAdjPlay, x, y)) { if (c.video->paused() || c.video->ended()) c.video->play(); else c.video->pause(); }
                        else if (c.video && inside(kAdjLoop, x, y)) c.video->loop = !c.video->loop;
                        else if (inside(grow(kAdjVol, 14), x, y)) {
                            adjDrag = true;
                            const float v = std::clamp(float(x - kAdjVol.left) / float(kAdjVol.right - kAdjVol.left), 0.f, 1.f);
                            mixCh(c.name).s.fader = v <= 0.01f ? -60.f : -40.f + 50.f * v;
                        } else if (inside(kAdjAir, x, y) && !(c.video && c.video->audioOnly())) { pickSource(adjIdx, false); }
                        else if (inside(kAdjDel, x, y)) {
                            if (!adjConfirm) adjConfirm = true;
                            else if (!tr.active()) {
                                if (c.video) c.video->pause();
                                reg.remove(size_t(adjIdx));
                                if (adjIdx == pgm) pgmId.clear();
                                if (adjIdx == pvw) pvwId.clear();
                                adjPath.clear();
                                adjConfirm = false;
                                chromeDirty = true;
                            }
                        }
                        continue;
                    }
                }
                if (inside(addTile, x, y)) { addMediaDialog(); continue; }
                bool hit = false;
                for (int i = 0; i < shown && !hit; ++i) {
                    const RECT& r = tiles[size_t(i)];
                    if (!inside(r, x, y)) continue;
                    hit = true;
                    if (!proMode && cams[size_t(i)].media && !cams[size_t(i)].compo && !cams[size_t(i)].replay &&
                        ((x > r.right - 34 && y < r.top + 34) || (cams[size_t(i)].video && cams[size_t(i)].video->audioOnly()))) {
                        // Simple : ⚙ (ou une musique, qui ne va pas à l'image) -> panneau Réglages
                        adjPath = cams[size_t(i)].path;
                        adjConfirm = false;
                        chromeDirty = true;
                        break;
                    }
                    if (cams[size_t(i)].media && !cams[size_t(i)].compo && x > r.right - 34 && y < r.top + 34) {   // ✕ : retirer le média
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
                    else if (inside(kSLive, x, y)) { outView = true; srcView = false; focus = 0; chromeDirty = true; scanHistory(); }
                    else if (inside(kSLogo, x, y)) { if (logo.texture || !cfg.logoText.empty()) logoOn = !logoOn; else pickLogo(); }
                    else if (inside(kSLogoPick, x, y)) pickLogo();
                    else if (inside(kSTitle, x, y)) setTitle(!titleOn);
                    else if (inside(kSName, x, y)) focus = 1;
                    else if (inside(kSRole, x, y)) focus = 2;
                    else if (inside(kSMixBtn, x, y)) { mixView = true; chromeDirty = true; }
                    else if (inside(kSAudioSrc, x, y)) {   // AFV -> chaque source en fixe -> AFV
                        std::vector<std::wstring> names;
                        for (auto& c : cams) if (c.main) names.push_back(c.name);
                        if (cfg.afv) { if (!names.empty()) { cfg.afv = false; fixAudio(names[0]); } }
                        else {
                            auto it = std::find(names.begin(), names.end(), cfg.audioFixed);
                            if (it == names.end() || it + 1 == names.end()) cfg.afv = true;
                            else fixAudio(*(it + 1));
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
                } else if (inside(kPCompose, x, y)) {
                    openEditor(cams, pvw);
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
                    for (int t = 0; t < 4; ++t) if (inside(tabRect(t), x, y)) { if (t == 3) { repView = true; chromeDirty = true; } else tab = t; }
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
                    if (inside(kPMixBtn, x, y)) { mixView = true; chromeDirty = true; continue; }
                    if (inside(kAfv, x, y)) {
                        cfg.afv = !cfg.afv;
                        if (!cfg.afv && n) fixAudio(cams[size_t(pgm)].name);
                        cfg.save();
                    } else if (inside(kPfl, x, y)) { for (auto& m : mixer.inputs) m->s.solo = false; }
                    int strip = 0;
                    for (int i = 0; i < n && strip < 13; ++i) {
                        if (!cams[size_t(i)].main || cams[size_t(i)].compo) continue;
                        const RECT r = stripRect(strip++);
                        if (!inside(r, x, y)) continue;
                        if (y >= r.bottom - 34 && x < r.left + 56) { auto& mm = mixCh(cams[size_t(i)].name).s; mm.mute = !mm.mute; }
                        else if (y >= r.bottom - 34) { const bool on = !mixCh(cams[size_t(i)].name).s.solo; for (auto& m : mixer.inputs) m->s.solo = false; mixCh(cams[size_t(i)].name).s.solo = on; }
                        else if (!cfg.afv) { fixAudio(cams[size_t(i)].name); cfg.save(); }
                    }
                    if (inside(kMaster, x, y) && y >= kMaster.bottom - 34) mixer.casque.mute = !mixer.casque.mute;
                } else if (inside(kPMacros, x, y)) {
                    for (int m = 0; m < 3; ++m) if (inside(kMacro[m], x, y)) { if (macRun == m) stopMacro(); else runMacro(m); }
                    if (inside(kMacEdit, x, y)) { macView = true; focus = 0; chromeDirty = true; if (cfg.macros.empty()) cfg.defaultMacros(); }
                    if (inside(kTalkBtn, x, y)) icMouse = true;
                }
            } else if (e.type == Ev::Move && adjDrag && adjIdx >= 0) {   // volume du média (panneau Réglages)
                const float v = std::clamp(float(x - kAdjVol.left) / float(kAdjVol.right - kAdjVol.left), 0.f, 1.f);
                mixCh(cams[size_t(adjIdx)].name).s.fader = v <= 0.01f ? -60.f : -40.f + 50.f * v;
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
        if (titleLive() && (titleA > 0 || titView)) titleDirty = true;   // heure, compte à rebours, texte défilant
        if (titleDirty) {
            const auto ref = titleOn ? titleSince : prevT0;
            renderTitle(std::max(0.0, std::chrono::duration<double>(std::chrono::steady_clock::now() - ref).count()));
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
        titleA = std::clamp(titleA + (cfg.tAnim == 2 ? (titleOn ? 1.f : -1.f) : (titleOn ? 0.12f : -0.2f)), 0.f, 1.f);
        ftbA = std::clamp(ftbA + (ftb ? 1.f : -1.f) / float(std::max(1, cfg.autoMs * kFps / 1000)), 0.f, 1.f);
        {   // replay à l'antenne : habillage, puis retour automatique au direct à la fin de l'extrait
            const int ri = replayIndex(cams);
            const bool repOn = ri >= 0 && repBadge && (tr.active() ? tr.to == ri : pgm == ri);
            repA = std::clamp(repA + (repOn ? 0.15f : -0.15f), 0.f, 1.f);
            if (ri >= 0 && pgm == ri && !tr.active() && repAuto && player && player->ended() &&
                std::chrono::steady_clock::now() - repAirAt > std::chrono::seconds(1))
                backToLive(cams);
        }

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
            const float e = titleOn && cfg.tAnim == 0 ? std::min(1.f, titleA * 1.2f) : 1.f;
            const int wx = std::max(1, int(float(W) * e));
            quad.draw(titleTex.Get(), comp.program(), RECT{0, 0, wx, H}, titleA, 0, 0, e, 1);
        }
        if (repA > 0) quad.draw(repTex.Get(), comp.program(), RECT{0, 0, W, H}, repA);
        if (ftbA > 0) quad.draw(blackTex.Get(), comp.program(), RECT{0, 0, W, H}, ftbA);
        // --- sorties plein écran
        if (outPgm.isOpen() && outPgm.closeRequested()) { outPgm.close(); chromeDirty = true; SetForegroundWindow(hwnd); }
        if (outMv.isOpen() && outMv.closeRequested()) { outMv.close(); chromeDirty = true; SetForegroundWindow(hwnd); }
        if (outPgm.isOpen()) outPgm.show(gpu.ctx.Get(), comp.program());
        if (outMv.isOpen()) {
            if (!mvTex) {
                D3D11_TEXTURE2D_DESC d{};
                d.Width = W;
                d.Height = H;
                d.MipLevels = d.ArraySize = 1;
                d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                d.SampleDesc.Count = 1;
                d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                gpu.device->CreateTexture2D(&d, nullptr, &mvTex);
                if (mvTex) mvUi.init(gpu, mvTex.Get());
            }
            if (mvTex) {
                // Multiview façon mélangeur : PREVIEW et PROGRAM en haut, 8 sources en dessous
                comp.clear(mvTex.Get());
                const RECT kMvPvw{8, 8, 952, 539}, kMvPgm{968, 8, 1912, 539};
                int pv = n ? std::clamp(cfg.pro ? pvw : (pgm + 1) % n, 0, n - 1) : -1;
                if (!cfg.pro && n > 1)   // Simple : la prochaine source avec une image (pas une musique)
                    for (int k = 1; k < n; ++k) {
                        const int j = (pgm + k) % n;
                        if (!(cams[size_t(j)].video && cams[size_t(j)].video->audioOnly())) { pv = j; break; }
                    }
                if (pv >= 0 && pgmFrames[size_t(pv)]) comp.blit(*pgmFrames[size_t(pv)], mvTex.Get(), kMvPvw);
                quad.draw(comp.program(), mvTex.Get(), kMvPgm, 1.f);
                auto mvTile = [](int i) { return RECT{8 + (i % 4) * 478, 556 + (i / 4) * 262, 8 + (i % 4) * 478 + 466, 556 + (i / 4) * 262 + 252}; };
                for (int i = 0; i < std::min(n, 8); ++i) {
                    const auto& f = tileFrames[size_t(i)] ? tileFrames[size_t(i)] : pgmFrames[size_t(i)];
                    if (f) comp.blit(*f, mvTex.Get(), mvTile(i));
                }
                mvUi.begin();
                auto lab = [&](const RECT& r, const std::wstring& s, Color c, float bw) {
                    mvUi.frame(rf(r), c, bw, 4);
                    mvUi.fill(rf(float(r.left), float(r.bottom) - 40, float(r.right), float(r.bottom)), Color{0, 0, 0, 0.6f});
                    mvUi.text(s, rf(float(r.left) + 12, float(r.bottom) - 40, float(r.right) - 12, float(r.bottom)), Font::Button, colors::text);
                };
                lab(kMvPvw, L"PREVIEW · " + (pv >= 0 ? cams[size_t(pv)].name : L"—"), green, 4);
                lab(kMvPgm, L"PROGRAM · " + (n ? cams[size_t(std::clamp(pgm, 0, n - 1))].name : L"—"), red, 5);
                for (int i = 0; i < std::min(n, 8); ++i)
                    if (cams[size_t(i)].video && cams[size_t(i)].video->audioOnly())
                        mvUi.text(cams[size_t(i)].video->paused() || cams[size_t(i)].video->ended() ? L"🎵  à l'arrêt" : L"🎵  en lecture", rf(mvTile(i)), Font::Large, Color{0.95f, 0.45f, 0.68f}, Align::Center);
                for (int i = 0; i < std::min(n, 8); ++i)
                    lab(mvTile(i), std::to_wstring(i + 1) + L"  " + cams[size_t(i)].name, i == pgm ? red : (cfg.pro && i == pvw) ? green : Color{0.3f, 0.32f, 0.36f}, i == pgm || (cfg.pro && i == pvw) ? 4.f : 2.f);
                SYSTEMTIME st;
                GetLocalTime(&st);
                wchar_t clk[16];
                swprintf(clk, 16, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
                mvUi.text(clk, rf(1500, 1030, 1904, 1074), Font::MonoBig, colors::text, Align::Right);
                if (rec.active()) mvUi.text(L"● REC", rf(1500, 990, 1904, 1030), Font::Button, red, Align::Right);
                if (liveCount()) mvUi.text(L"● EN DIRECT", rf(1200, 990, 1500, 1030), Font::Button, red, Align::Right);
                mvUi.end();
                outMv.show(gpu.ctx.Get(), mvTex.Get());
            }
        }
        if (remote.running()) {   // écrans distants : images 640×360 relues sans attendre le GPU (une image de retard)
            const auto tn = std::chrono::steady_clock::now();
            for (const auto& name : remote.wantedFeeds()) {
                RemoteFeed& fd = remoteFeeds[name];
                if (!fd.small) {
                    D3D11_TEXTURE2D_DESC d{};
                    d.Width = 640; d.Height = 360; d.MipLevels = d.ArraySize = 1;
                    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
                    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    gpu.device->CreateTexture2D(&d, nullptr, &fd.small);
                    d.BindFlags = 0; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    gpu.device->CreateTexture2D(&d, nullptr, &fd.stage);
                    if (!fd.small || !fd.stage) { fd.small.Reset(); continue; }
                }
                if (fd.pending) {
                    D3D11_MAPPED_SUBRESOURCE m{};
                    if (FAILED(gpu.ctx->Map(fd.stage.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) continue;
                    remote.setFrame(name, static_cast<const uint8_t*>(m.pData), 640, 360, int(m.RowPitch));
                    gpu.ctx->Unmap(fd.stage.Get(), 0);
                    fd.pending = false;
                }
                const bool big = name == "pgm" || name == "pvw";
                if (tn - fd.at < std::chrono::milliseconds(big ? 80 : 200)) continue;
                fd.at = tn;
                comp.clear(fd.small.Get());   // cible effacée : le dessin se mélange à ce qu'elle contient
                bool drawn = false;
                if (name == "pgm") {
                    quad.draw(comp.program(), fd.small.Get(), RECT{0, 0, 640, 360}, 1.f);
                    drawn = true;
                } else {
                    const int i = name == "pvw" ? (n ? std::clamp(pvw, 0, n - 1) : -1) : (name.size() > 1 && name[0] == 's' ? std::atoi(name.c_str() + 1) : -1);
                    // index « sN » : rang dans la liste publiée (le lecteur de replay n'y figure pas)
                    int idx = i;
                    if (name[0] == 's' && i >= 0) {
                        idx = -1;
                        for (int q = 0, r = 0; q < n; ++q) {
                            if (cams[size_t(q)].replay) continue;
                            if (r++ == i) { idx = q; break; }
                        }
                    }
                    const FramePtr f = idx >= 0 && idx < n ? (name == "pvw" ? pgmFrames[size_t(idx)] : tileFrames[size_t(idx)]) : nullptr;
                    if (f) {
                        if (!compoScratch) compoScratch = comp.createBgra();
                        comp.clear(compoScratch.Get());
                        comp.blit(*f, compoScratch.Get(), RECT{0, 0, W, H});
                        quad.draw(compoScratch.Get(), fd.small.Get(), RECT{0, 0, 640, 360}, 1.f);
                        drawn = true;
                    }
                }
                if (drawn) { gpu.ctx->CopyResource(fd.stage.Get(), fd.small.Get()); fd.pending = true; }
            }
        }
        if (rec.encoding()) {
            ID3D11Texture2D* target = nv12Ring[size_t(ringPos)].Get();
            ringPos = (ringPos + 1) % int(nv12Ring.size());
            comp.toNv12(comp.program(), target);
            rec.enc->submit(target, rec.frames * 90000 / kFps);
            ++rec.frames;
        }

        mark(4);
        gStage = 5;
        // --- audio : vumètres de toutes les sources ; écoute et enregistrement de la source du son
        {   // macros : fondus audio en cours, puis étapes de la macro qui tourne
            const auto now = std::chrono::steady_clock::now();
            for (auto it = fades.begin(); it != fades.end();) {
                float* f = nullptr;
                if (it->id.empty()) f = &mixer.pgm.fader;
                else if (MixerInput* m = mixer.find(it->id)) f = &m->s.fader;
                const float k = it->dur > 0 ? std::min(1.f, std::chrono::duration<float>(now - it->t0).count() / it->dur) : 1.f;
                if (f) *f = it->from + (it->to - it->from) * k;
                if (!f || k >= 1.f) it = fades.erase(it); else ++it;
            }
            int guard = 0;
            while (macRun >= 0 && macRun < int(cfg.macros.size()) && guard++ < 32) {
                const MacroDef& mac = cfg.macros[size_t(macRun)];
                if (now < macWait || tr.active()) break;
                if (macWaitMedia) {
                    if (n && cams[size_t(std::clamp(pgm, 0, n - 1))].video && !cams[size_t(std::clamp(pgm, 0, n - 1))].video->ended()) break;
                    macWaitMedia = false;
                }
                if (macStep >= mac.steps.size()) { say(L"Macro " + mac.name + L" terminée"); macRun = -1; break; }
                const MacroStep s = mac.steps[macStep++];
                auto target = [&]() {   // source nommée, sinon la première caméra
                    if (!s.arg.empty()) return indexByName(s.arg);
                    for (int i = 0; i < n; ++i) if (!cams[size_t(i)].media) return i;
                    return n ? 0 : -1;
                };
                switch (s.type) {
                case 0: { const int i = target(); if (i >= 0) { pgm = i; if (cfg.pro && pvw == pgm) pvw = std::min(n - 1, pgm + 1); } break; }
                case 1: { const int i = target(); if (i >= 0) startTransition(i, cfg.trans, cfg.autoMs); break; }
                case 2: {
                    const int i = s.arg.empty() ? pgm : indexByName(s.arg);
                    if (i >= 0 && i < n && cams[size_t(i)].video) { cams[size_t(i)].video->seek(0); cams[size_t(i)].video->play(); }
                    break;
                }
                case 3: {
                    const std::string id = narrow(s.arg);
                    float* f = id.empty() ? &mixer.pgm.fader : nullptr;
                    if (!f) if (MixerInput* m = mixer.find(id)) f = &m->s.fader;
                    if (f) {
                        fades.erase(std::remove_if(fades.begin(), fades.end(), [&](const AudioFade& a) { return a.id == id; }), fades.end());
                        if (s.dur > 0) fades.push_back({id, *f, s.val, now, s.dur}); else *f = s.val;
                    }
                    break;
                }
                case 4: logoOn = s.val > 0; break;
                case 5:
                    if (s.val > 0 && !s.arg.empty())
                        for (auto& t : cfg.titles) if (t.name == s.arg) { cfg.titleName = t.name; cfg.titleRole = t.role; titleDirty = true; titleOn = false; titleA = 0; break; }
                    setTitle(s.val > 0);
                    break;
                case 6: if ((s.val > 0) != rec.recording) toggleRec(); break;
                case 7: if (s.val > 0) startLive(); else stopLive(); break;
                case 8:
                    if (s.val < 0) macWaitMedia = true;
                    else macWait = now + std::chrono::milliseconds(int(s.val * 1000));
                    break;
                default: ftb = s.val > 0; break;
                }
            }
        }
        if (plIdx >= 0 && plIdx < int(cfg.playlist.size()) && !tr.active()) {   // playlist : enchaînement automatique
            const int i = indexByPath(cams, cfg.playlist[size_t(plIdx)]);
            if (i < 0) plIdx = -1;
            else if (i == pgm && cams[size_t(i)].video && cams[size_t(i)].video->ended() && cfg.plAuto) {
                int next = plIdx + 1;
                if (next >= int(cfg.playlist.size())) next = cfg.plLoop ? 0 : -1;
                if (next >= 0) playItem(cams, next);
                else {
                    plIdx = -1;
                    const int to = cfg.plEnd.empty() ? -1 : indexByName(cfg.plEnd);
                    if (to >= 0) startTransition(to, cfg.trans, cfg.autoMs);
                    say(L"Playlist terminée");
                }
            }
        }
        for (int i = 0; i < n; ++i) {   // chaque caméra : AAC -> PCM -> voie du mélangeur
            const auto& c = cams[size_t(i)];
            if (!c.main || c.media) continue;
            auto packets = c.main->takeAudio();
            auto& m = meters[c.id];
            MixerInput& mi = mixCh(c.name);
            if (!m) {
                m = std::make_unique<AudioMonitor>();
                m->playback = false;
                const std::string id = mi.id;
                m->onPcm = [&mixer, id](const int16_t* pcm, size_t frames, int rate, int ch) { mixer.push16(id, pcm, frames, rate, ch); };
            }
            for (auto& a : packets) m->push(a.adts.data(), a.adts.size());
            m->takePeak();
            levels[c.id] = mi.s.mute ? -90.f : mi.inDb;
        }
        for (auto& c : cams) {   // médias : PCM du lecteur -> voie du mélangeur
            if (!c.media || !c.video || !c.video->hasAudio()) continue;
            MixerInput& mi = mediaCh(c);
            auto p = c.video->takePcm();
            if (!p.data.empty() && p.channels) mixer.push16(mi.id, p.data.data(), p.data.size() / size_t(p.channels), p.rate, p.channels);
        }
        if (n) {   // une scène composée prend le son de sa couche du fond (la première source présente)
            std::wstring air = cams[size_t(std::clamp(pgm, 0, n - 1))].name;
            if (cams[size_t(std::clamp(pgm, 0, n - 1))].compo)
                for (auto& c : cfg.compos)
                    if (compoId(c) == cams[size_t(std::clamp(pgm, 0, n - 1))].id)
                        for (auto& l : c.layers) if (l.vis && indexByName(l.src) >= 0) { air = l.src; break; }
            mixer.setOnAir(narrow(air));
        }
        mixer.afv = cfg.afv;
        soloIdx = -1;
        for (int i = 0; i < n; ++i)
            if (MixerInput* mi = mixer.find(narrow(cams[size_t(i)].name)); mi && mi->s.solo) { soloIdx = i; break; }
        if (rec.encoding() && !mixer.encode) {   // nouvelle compression : l'horloge du son repart avec celle de l'image
            mixer.resetEncodeClock();
            rec.audioOffset = rec.frames * 90000 / kFps;
            rec.lastAudioPts = -1;
        }
        mixer.encode = rec.encoding();
        mixer.process();
        masterDb = std::max(mixer.pgmDb[0], mixer.pgmDb[1]);

        mark(5);
        gStage = 6;
        if (edView && !cfg.compos.empty()) {   // ================================================ ÉDITEUR DE SCÈNE & COUCHES (maquette 04)
            edCompo = std::clamp(edCompo, 0, int(cfg.compos.size()) - 1);
            const Compo& cp = cfg.compos[size_t(edCompo)];
            if (edSel >= int(cp.layers.size())) edSel = int(cp.layers.size()) - 1;
            const float sc = float(kECanvas.right - kECanvas.left) / float(W);
            auto cx = [&](int px) { return float(kECanvas.left) + float(px) * sc; };
            auto cy = [&](int py) { return float(kECanvas.top) + float(py) * sc; };
            const int ci = indexById(cams, compoId(cp));
            const bool onAir = ci >= 0 && ci == pgm, onPvw = ci >= 0 && proMode && ci == pvw;
            auto kindOf = [&](const std::wstring& nm) {
                const int i = indexByName(nm);
                if (i < 0) return std::wstring(L"absente");
                return std::wstring(cams[size_t(i)].media ? L"Média" : L"Caméra");
            };

            if (viewDirty || compoTick % 6 == 0) {   // décor redessiné sur changement, sinon 10 fois/s
            viewDirty = false;
            ui.begin();
            ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
            ui.fill(rf(0, 0, W, 72), Color{0.055f, 0.06f, 0.07f});
            ui.fill(rf(0, 71, W, 72), line);
            button(kEBack, L"← Régie", btn, colors::text);
            button(kEName, L"Scène : " + cp.name + (cfg.compos.size() > 1 ? L"  ▸" : L""), btn, colors::text);
            button(kENew, L"+ Nouvelle", btn, colors::text);
            {
                const std::wstring st = onAir ? L"À L'ANTENNE · EN DIRECT" : onPvw ? L"ÉDITION DANS PREVIEW" : L"HORS ANTENNE";
                const Color fg = onAir ? red : onPvw ? green : colors::dim, bgc = onAir ? redDeep : onPvw ? greenDeep : btn;
                const float w = ui.measure(st, Font::Label) + 28;
                ui.fill(rf(592, 20, 592 + w, 52), bgc, 6);
                ui.text(st, rf(592, 20, 592 + w, 52), Font::Label, fg, Align::Center);
            }
            button(kEAlign, std::wstring(L"Aligner : ") + kAlignNames[edAlign], btn, edSel >= 0 ? colors::text : colors::dim, Font::Body);
            button(kESnap, L"Magnétisme", edSnap ? Color{0.08f, 0.14f, 0.3f} : btn, colors::text, Font::Button, edSnap ? blue : line);
            button(kESafe, L"Zones sûres", edSafe ? Color{0.08f, 0.14f, 0.3f} : btn, colors::text, Font::Button, edSafe ? blue : line);
            button(kEUndo, L"Annuler", btn, edUndo.empty() ? colors::dim : colors::text);
            const bool armed = std::chrono::steady_clock::now() - edDelArm < std::chrono::seconds(4);
            button(kEDel, armed ? L"Confirmer ?" : L"Supprimer la scène", armed ? redDeep : btn, armed ? red : colors::text, Font::Button, armed ? red : line);
            button(kEPvw, proMode ? L"Envoyer en PVW" : L"Mettre à l'antenne", Color{0.13f, 0.7f, 0.36f}, Color{0.02f, 0.08f, 0.04f}, Font::Button, Color{0.13f, 0.7f, 0.36f});

            // ---- couches
            card(kELeft);
            label(L"COUCHES GLOBALES (TOUTES SCÈNES)", 30, 96, 320);
            auto globalRow = [&](const RECT& r, const std::wstring& nm, bool on) {
                ui.fill(rf(r), Color{0.07f, 0.075f, 0.09f}, 8);
                ui.text(nm, rf(float(r.left) + 14, float(r.top), float(r.right) - 90, float(r.bottom)), Font::Body, colors::text);
                ui.text(on ? L"affiché" : L"masqué", rf(float(r.right) - 90, float(r.top), float(r.right) - 12, float(r.bottom)), Font::Small, on ? green : colors::dim, Align::Right);
            };
            globalRow(kEGlobal0, L"Logo " + (cfg.logoPath.empty() ? cfg.logoText : cfg.logoPath.substr(cfg.logoPath.find_last_of(L"\\/") + 1)), logoOn);
            globalRow(kEGlobal1, L"Titre — " + cfg.titleName, titleOn);
            label(L"COUCHES DE LA SCÈNE", 30, 226, 320);
            for (int k = 0; k < kERows && k < int(cp.layers.size()); ++k) {
                const RECT r = edRow(k);
                const int li = int(cp.layers.size()) - 1 - k;
                const CompoLayer& l = cp.layers[size_t(li)];
                const bool sel = li == edSel;
                ui.fill(rf(r), sel ? Color{0.08f, 0.13f, 0.25f} : Color{0.07f, 0.075f, 0.09f}, 8);
                if (sel) ui.frame(rf(r), blue, 1.5f, 8);
                const std::wstring kind = kindOf(l.src);
                ui.text(l.src.empty() ? L"(sans source)" : l.src, rf(float(r.left) + 14, float(r.top), float(r.right) - 130, float(r.bottom)), Font::Body,
                        l.vis ? colors::text : colors::dim);
                ui.text(kind, rf(float(r.right) - 130, float(r.top), float(r.right) - 48, float(r.bottom)), Font::Small, kind == L"absente" ? amber : colors::dim, Align::Right);
                ui.text(l.vis ? L"◉" : L"○", rf(float(r.right) - 44, float(r.top), float(r.right), float(r.bottom)), Font::Body, l.vis ? colors::text : colors::dim, Align::Center);
            }
            if (cp.layers.empty()) ui.textBlock(L"Aucune couche : choisissez une disposition ou « + Couche ».", rf(30, 256, 344, 330), Font::Small, colors::dim);
            const Color selFg = edSel >= 0 ? colors::text : colors::dim;
            button(kEUp, L"Monter", btn, selFg, Font::Body);
            button(kEDown, L"Descendre", btn, selFg, Font::Body);
            button(kERemove, L"Retirer", btn, selFg, Font::Body);
            button(kEAdd, L"+ Couche", btn, colors::text);
            button(kEDup, L"Dupliquer", btn, selFg);
            {
                ui.fill(rf(kEBg), Color{0.07f, 0.075f, 0.09f}, 8);
                const float* b = kCompoBg[std::clamp(cp.bg, 0, kCompoBgCount - 1)];
                ui.fill(rf(float(kEBg.left) + 12, float(kEBg.top) + 11, float(kEBg.left) + 32, float(kEBg.top) + 31), Color{b[0], b[1], b[2], 1}, 4);
                ui.frame(rf(float(kEBg.left) + 12, float(kEBg.top) + 11, float(kEBg.left) + 32, float(kEBg.top) + 31), line, 1.f, 4);
                ui.text(std::wstring(L"Fond ") + kCompoBgNames[std::clamp(cp.bg, 0, kCompoBgCount - 1)], rf(float(kEBg.left) + 44, float(kEBg.top), float(kEBg.right) - 80, float(kEBg.bottom)), Font::Body, colors::text);
                ui.text(L"Couleur", rf(float(kEBg.right) - 90, float(kEBg.top), float(kEBg.right) - 12, float(kEBg.bottom)), Font::Small, colors::dim, Align::Right);
            }

            // ---- image (la vidéo est posée après le décor)
            card(kECard);
            ui.fill(rf(kECanvas), Color{0, 0, 0, 1});

            // ---- dispositions
            card(kELayouts);
            label(L"DISPOSITIONS MULTICAMÉRAS", 388, 750, 500);
            static const std::vector<std::wstring> kDemo{L"a", L"b", L"c", L"d", L"e", L"f"};
            for (int k = 0; k < 6; ++k) {
                const RECT r = edPreset(k);
                ui.fill(rf(r), Color{0.07f, 0.075f, 0.09f}, 10);
                ui.frame(rf(r), line, 1.f, 10);
                const float tx = float(r.left) + 10, ty = float(r.top) + 10, tw = float(r.right - r.left) - 20, ts = tw / float(W);
                ui.fill(rf(tx, ty, tx + tw, ty + float(H) * ts), Color{0.1f, 0.11f, 0.13f}, 4);
                const auto ls = compoPreset(k, kDemo);
                for (size_t q = 0; q < ls.size(); ++q) {
                    const CompoLayer& l = ls[q];
                    const bool big = k == 4 && q == 0;
                    ui.fill(rf(tx + float(l.x) * ts, ty + float(l.y) * ts, tx + float(l.x + l.w) * ts, ty + float(l.y + l.h) * ts),
                            big ? Color{0.88f, 0.89f, 0.92f, 1} : q == 0 && k == 0 ? Color{0.2f, 0.21f, 0.25f, 1} : Color{0.3f, 0.32f, 0.37f, 1}, 2);
                }
                ui.textBlock(kPresetNames[k], rf(float(r.left) + 6, ty + float(H) * ts + 4, float(r.right) - 6, float(r.bottom) - 2), Font::Small, colors::text);
            }
            if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(kEHelp), Font::Body, amber, Align::Center);
            else
                ui.textBlock(L"Glisser : déplacer · coins : agrandir (proportions gardées) · côtés : étirer · flèches : 1 px (Ctrl : 10 px)\n"
                             L"Suppr : retirer la couche · Ctrl+D : dupliquer · Ctrl+Z : annuler · Échap : désélectionner. Tout est enregistré dans le projet.",
                             rf(float(kEHelp.left) + 16, float(kEHelp.top) + 10, float(kEHelp.right) - 16, float(kEHelp.bottom)), Font::Small, colors::dim);

            // ---- réglages de la couche
            card(kERight);
            if (edSel < 0) {
                label(L"COUCHE", 1520, 96);
                ui.textBlock(L"Choisissez une couche dans la liste ou cliquez dans l'image pour régler sa position, sa taille, son opacité et son rognage.",
                             rf(1520, 126, 1890, 260), Font::Body, colors::dim);
            } else {
                const CompoLayer& l = cp.layers[size_t(edSel)];
                label(L"SOURCE", 1520, 96);
                ui.fill(rf(kESrc), ui_colors::field, 8);
                ui.frame(rf(kESrc), line, 1.5f, 8);
                ui.text(l.src + L"  · " + kindOf(l.src), rf(float(kESrc.left) + 14, float(kESrc.top), float(kESrc.right) - 40, float(kESrc.bottom)), Font::Body, colors::text);
                ui.text(L"▸", rf(float(kESrc.right) - 36, float(kESrc.top), float(kESrc.right) - 8, float(kESrc.bottom)), Font::Body, colors::dim, Align::Center);
                label(L"TRANSFORMATION", 1520, 172);
                static const wchar_t* const fnames[9] = {L"X", L"Y", L"Largeur", L"Hauteur", L"Opacité %", L"H", L"B", L"G", L"D"};
                const int vals[9] = {l.x, l.y, l.w, l.h, l.op, l.ct, l.cb, l.cl, l.cr};
                for (int f = 0; f < 9; ++f) {
                    const RECT r = edFieldRect(f);
                    ui.text(fnames[f], rf(float(r.left), float(r.top) - 26, float(r.right), float(r.top) - 2), Font::Small, colors::dim);
                    field(r, edField == f ? edBuf : std::to_wstring(vals[f]), edField == f, Font::Mono);
                }
                ui.text(L"Visibilité", rf(float(kEVis.left), float(kEVis.top) - 26, float(kEVis.right), float(kEVis.top) - 2), Font::Small, colors::dim);
                button(kEVis, l.vis ? L"Visible" : L"Masquée", l.vis ? btn : Color{0.17f, 0.12f, 0.03f}, l.vis ? colors::text : amber, Font::Body);
                label(L"ROGNAGE (PIXELS DE LA SOURCE)", 1520, 436, 370);
                button(kEFill, L"Remplir le cadre", btn, colors::text, Font::Body);
                button(kEFull, L"Plein cadre", btn, colors::text, Font::Body);
                button(kENoCrop, L"Sans rognage", btn, colors::text, Font::Body);
                ui.textBlock(L"« Remplir le cadre » rogne la source pour qu'elle remplisse la couche sans être déformée. "
                             L"Clic sur un champ, tapez la valeur, Entrée (Tab : champ suivant).",
                             rf(1520, 660, 1890, 780), Font::Small, colors::dim);
            }
            ui.end();
            ++chromeCount;
            }
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            if (ci >= 0 && pgmFrames[size_t(ci)]) comp.blit(*pgmFrames[size_t(ci)], uiTex.Get(), kECanvas);
            over.begin();
            if (onAir || onPvw) {
                const D2D1_RECT_F b = rf(float(kECanvas.left), float(kECanvas.top), float(kECanvas.left) + 64, float(kECanvas.top) + 30);
                over.fill(b, onAir ? red : green, 4);
                over.text(onAir ? L"PGM" : L"PVW", b, Font::Button, Color{0.02f, 0.03f, 0.04f, 1}, Align::Center);
            }
            over.frame(rf(kECanvas), onAir ? red : onPvw ? green : line, 2.f);
            if (edSafe) {   // zones sûres : action 90 %, titres 80 %
                over.frame(rf(cx(W / 20), cy(H / 20), cx(W - W / 20), cy(H - H / 20)), Color{1, 1, 1, 0.45f}, 1.f);
                over.frame(rf(cx(W / 10), cy(H / 10), cx(W - W / 10), cy(H - H / 10)), Color{1, 0.8f, 0.3f, 0.45f}, 1.f);
            }
            for (int q = 0; q < int(cp.layers.size()); ++q) {
                const CompoLayer& l = cp.layers[size_t(q)];
                if (q == edSel) continue;
                over.frame(rf(cx(l.x), cy(l.y), cx(l.x + l.w), cy(l.y + l.h)), Color{1, 1, 1, l.vis ? 0.18f : 0.08f}, 1.f);
                if (indexByName(l.src) < 0)
                    over.text(l.src + L" absente", rf(cx(l.x), cy(l.y), cx(l.x + l.w), cy(l.y + l.h)), Font::Small, amber, Align::Center);
            }
            const Color mag{0.85f, 0.4f, 0.9f, 0.9f};
            if (edGuideX >= 0) over.line(rf(cx(edGuideX), float(kECanvas.top), cx(edGuideX), float(kECanvas.bottom)), mag, 1.f);
            if (edGuideY >= 0) over.line(rf(float(kECanvas.left), cy(edGuideY), float(kECanvas.right), cy(edGuideY)), mag, 1.f);
            if (edSel >= 0) {
                const CompoLayer& l = cp.layers[size_t(edSel)];
                over.frame(rf(cx(l.x), cy(l.y), cx(l.x + l.w), cy(l.y + l.h)), blue, 2.f);
                for (int k = 2; k <= 9; ++k) {
                    float hx, hy;
                    edHandle(l, k, hx, hy);
                    over.fill(rf(hx - 6, hy - 6, hx + 6, hy + 6), Color{1, 1, 1, 1}, 2);
                    over.frame(rf(hx - 6, hy - 6, hx + 6, hy + 6), blue, 2.f, 2);
                }
                const std::wstring tag = std::to_wstring(l.w) + L" × " + std::to_wstring(l.h) + L"  ·  x " + std::to_wstring(l.x) + L"  y " + std::to_wstring(l.y);
                const float tw = over.measure(tag, Font::Mono) + 20;
                float tx = std::clamp(cx(l.x), float(kECanvas.left), float(kECanvas.right) - tw), ty = cy(l.y + l.h) + 10;
                if (ty + 30 > float(kECard.bottom) - 4) ty = cy(l.y) - 40;
                over.fill(rf(tx, ty, tx + tw, ty + 30), blue, 5);
                over.text(tag, rf(tx, ty, tx + tw, ty + 30), Font::Mono, colors::text, Align::Center);
            }
            over.end();
            {
                ComPtr<ID3D11Texture2D> back;
                swap->GetBuffer(0, IID_PPV_ARGS(&back));
                gpu.ctx->CopyResource(back.Get(), uiTex.Get());
                swap->Present(1, 0);
            }
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }

        if (supView) {   // ================================================ SUPERVISION & CALIBRATION (maquette 09)
            const auto tnow = std::chrono::steady_clock::now();
            std::vector<int> camIdx;
            for (int i = 0; i < n; ++i) if (!cams[size_t(i)].media && cams[size_t(i)].main) camIdx.push_back(i);
            if (indexById(cams, calCam) < 0 && !camIdx.empty()) calCam = cams[size_t(camIdx[0])].id;
            const int ci = indexById(cams, calCam);
            // ---- calibration : flash blanc une fois par seconde, bip au même instant ; on cherche le flash dans l'image reçue
            const double ct = std::chrono::duration<double>(tnow - calT0).count();
            bool flashOn = false;
            if (calRun) {
                if (ci < 0) calRun = false;
                const int k = int(ct);
                flashOn = ct - k < 0.2 && ct < 30;
                if (k != calFlashNo && ct < 30) { calFlashNo = k; PlaySoundW(reinterpret_cast<LPCWSTR>(beepWav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT); }
                if (!calTex) {
                    D3D11_TEXTURE2D_DESC d{};
                    d.Width = 64; d.Height = 36; d.MipLevels = d.ArraySize = 1;
                    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
                    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    gpu.device->CreateTexture2D(&d, nullptr, &calTex);
                    d.BindFlags = 0; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    for (auto& s : calStage) gpu.device->CreateTexture2D(&d, nullptr, &s);
                }
                auto onLum = [&](double t, float lum) {   // front montant de la luminance = flash reçu
                    calLum.push_back({t, lum});
                    while (!calLum.empty() && calLum.front().first < t - 3) calLum.pop_front();
                    float lo = 255, hi = 0;
                    for (auto& p : calLum) { lo = std::min(lo, p.second); hi = std::max(hi, p.second); }
                    if (hi - lo < 6) return;
                    const float up = lo + (hi - lo) * 0.6f, down = lo + (hi - lo) * 0.4f;
                    if (!calAbove && lum > up) {
                        calAbove = true;
                        const double ph = (t - std::floor(t)) * 1000;   // le flash part à chaque seconde pleine
                        if (t > 1 && ph < 950) calVid.push_back(ph);
                    } else if (calAbove && lum < down) calAbove = false;
                };
                if (calTex && ci >= 0) {
                    if (calIssued >= 3) {   // lecture de l'image copiée il y a 3 images (pas d'attente du GPU)
                        D3D11_MAPPED_SUBRESOURCE m{};
                        if (SUCCEEDED(gpu.ctx->Map(calStage[calRing].Get(), 0, D3D11_MAP_READ, 0, &m))) {
                            double sum = 0;
                            for (int yy = 0; yy < 36; ++yy) {
                                const uint8_t* row = static_cast<const uint8_t*>(m.pData) + size_t(yy) * m.RowPitch;
                                for (int xx = 0; xx < 64; ++xx) sum += 0.114 * row[xx * 4] + 0.587 * row[xx * 4 + 1] + 0.299 * row[xx * 4 + 2];
                            }
                            gpu.ctx->Unmap(calStage[calRing].Get(), 0);
                            onLum(calStageT[calRing], float(sum / (64 * 36)));
                        }
                    }
                    comp.clear(mixA.Get());
                    if (pgmFrames[size_t(ci)]) comp.blit(*pgmFrames[size_t(ci)], mixA.Get(), RECT{0, 0, W, H});
                    comp.clear(calTex.Get());
                    quad.draw(mixA.Get(), calTex.Get(), RECT{0, 0, 64, 36}, 1.f);
                    gpu.ctx->CopyResource(calStage[calRing].Get(), calTex.Get());
                    calStageT[calRing] = ct;
                    calRing = (calRing + 1) % 3;
                    ++calIssued;
                }
                if (MixerInput* mi = ci >= 0 ? mixer.find(narrow(cams[size_t(ci)].name)) : nullptr) {   // bip entendu par le micro de la caméra
                    if (!calAudAbove && mi->inDb > -30) {
                        calAudAbove = true;
                        const double ph = (ct - std::floor(ct)) * 1000;
                        if (ct > 1 && ph < 950) calAud.push_back(ph);
                    } else if (calAudAbove && mi->inDb < -42) calAudAbove = false;
                }
                if (ct >= 31) {   // fin : médianes
                    calRun = false;
                    CalResult r;
                    r.flashes = int(calVid.size());
                    r.beeps = int(calAud.size());
                    if (calVid.size() >= 5) r.latMs = median(calVid);
                    if (calVid.size() >= 5 && calAud.size() >= 5) r.avMs = median(calAud) - median(calVid);
                    calRes[calCam] = r;
                    const std::wstring nm = cams[size_t(ci)].name;
                    if (r.latMs < 0) logEvent(L"Calibration de " + nm + L" : flash non détecté (" + std::to_wstring(r.flashes) + L" vus) — cadrez le carré blanc", true);
                    else logEvent(L"Calibration de " + nm + wfmt(L" : latence %.0f ms", r.latMs) + (r.avMs != -1 ? wfmt(L", décalage A/V %+.0f ms", r.avMs) : std::wstring(L", son non mesuré")));
                    std::printf("[calibration] %s : %d flashs, %d bips, latence %.0f ms, A/V %.0f ms\n", narrow(nm).c_str(), r.flashes, r.beeps, r.latMs, r.avMs);
                }
            }

            if (viewDirty || calRun || compoTick % 6 == 0) {   // décor redessiné sur changement (à chaque image pendant la calibration)
            viewDirty = false;
            ui.begin();
            ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
            ui.fill(rf(0, 0, W, 76), Color{0.055f, 0.06f, 0.07f});
            ui.fill(rf(0, 75, W, 76), line);
            button(kSBack, L"← Régie", btn, colors::text);
            ui.text(L"Supervision", rf(168, 0, 460, 76), Font::Normal, colors::text);
            if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(470, 0, 1620, 76), Font::Small, amber, Align::Center);
            else ui.text(L"Mesures réelles, rafraîchies chaque seconde", rf(470, 0, 1620, 76), Font::Small, colors::dim, Align::Right);
            button(kVExport, L"Exporter le journal", btn, colors::text);

            // ---- alertes
            struct Alert { std::wstring who, what; };
            std::vector<Alert> alerts;
            for (int i : camIdx) {
                const Camera& c = cams[size_t(i)];
                const std::string st = c.main->status();
                std::vector<std::wstring> w;
                if (!c.stats.connected) w.push_back(L"signal perdu");
                else {
                    const int bat = statField(st, "bat").empty() ? 100 : std::atoi(statField(st, "bat").c_str());
                    const int rssi = statField(st, "rssi").empty() ? 0 : std::atoi(statField(st, "rssi").c_str());
                    if (bat < 20) w.push_back(L"batterie " + std::to_wstring(bat) + L" %");
                    if (rssi < -75 && rssi != 0) w.push_back(L"Wi-Fi faible (" + std::to_wstring(rssi) + L" dBm)");
                    if (c.stats.decodeFps > 0 && c.stats.decodeFps < 24) w.push_back(wfmt(L"%.1f i/s seulement", c.stats.decodeFps));
                    if (c.stats.arrivalLagMs > 150) w.push_back(wfmt(L"retard qui monte (+%.0f ms)", c.stats.arrivalLagMs));
                }
                if (!w.empty()) {
                    std::wstring s;
                    for (auto& x : w) s += (s.empty() ? L"" : L" · ") + x;
                    alerts.push_back({c.name, s});
                }
            }
            for (size_t i = 0; i < live.size() && i < cfg.dests.size(); ++i)
                if (live[i] && liveSt[i].state != LiveStatus::Live && liveSt[i].state != LiveStatus::Off)
                    alerts.push_back({cfg.dests[i].name, liveSt[i].state == LiveStatus::Error ? widen(liveSt[i].message) : L"reconnexion en cours (" + std::to_wstring(liveSt[i].retries) + L") — l'enregistrement et les autres destinations ne sont pas affectés"});
            if (alerts.empty()) {
                const RECT a{12, 84, 1908, 140};
                ui.fill(rf(a), Color{0.05f, 0.13f, 0.08f}, 10);
                ui.frame(rf(a), Color{0.12f, 0.4f, 0.22f}, 1.5f, 10);
                ui.text(L"Tout va bien  ·  " + std::to_wstring(camIdx.size()) + (camIdx.size() > 1 ? L" caméras" : L" caméra") + L" · aucune alerte",
                        rf(36, 84, 1890, 140), Font::Body, green);
            }
            for (size_t k = 0; k < alerts.size() && k < 2; ++k) {
                const RECT a = alerts.size() == 1 ? RECT{12, 84, 1908, 140} : RECT{12 + int(k) * 954, 84, 950 + int(k) * 958, 140};
                ui.fill(rf(a), Color{0.17f, 0.12f, 0.03f}, 10);
                ui.frame(rf(a), Color{0.5f, 0.36f, 0.08f}, 1.5f, 10);
                const float w = ui.measure(alerts[k].who, Font::Button) + 20;
                ui.text(alerts[k].who, rf(float(a.left) + 22, float(a.top), float(a.left) + 22 + w, float(a.bottom)), Font::Button, amber);
                ui.text(alerts[k].what, rf(float(a.left) + 26 + w, float(a.top), float(a.right) - 16, float(a.bottom)), Font::Body, colors::text);
            }

            // ---- tableau des sources
            card(kVTable);
            static const wchar_t* heads[12] = {L"SOURCE", L"RÉSOLUTION", L"I/S RÉEL", L"DÉBIT", L"RTT", L"RETARD", L"PERTES", L"WI-FI", L"AUDIO", L"BATTERIE", L"REC ISO", L"ÉTAT"};
            static const float cx[13] = {30, 250, 500, 620, 760, 880, 1010, 1130, 1320, 1440, 1570, 1700, 1900};
            for (int k = 0; k < 12; ++k) ui.text(heads[k], rf(cx[k], 162, cx[k + 1] - 8, 194), Font::Label, colors::dim);
            if (camIdx.empty()) ui.text(L"Aucune caméra connectée : lancez Zu Camera sur un téléphone relié au même Wi-Fi.", rf(30, 200, 1890, 240), Font::Body, colors::dim);
            for (size_t r = 0; r < camIdx.size() && r < size_t(kVRows); ++r) {
                const int i = camIdx[r];
                const Camera& c = cams[size_t(i)];
                const float y = 200.f + float(r) * 40.f;
                const std::string st = c.main->status();
                const bool on = c.stats.connected;
                const int bat = statField(st, "bat").empty() ? -1 : std::atoi(statField(st, "bat").c_str());
                const int rssi = statField(st, "rssi").empty() ? 0 : std::atoi(statField(st, "rssi").c_str());
                const int f = std::atoi(statField(st, "f").c_str());
                const bool warn = !on || (bat >= 0 && bat < 20) || (rssi < -75 && rssi != 0) || (c.stats.decodeFps > 0 && c.stats.decodeFps < 24) || c.stats.arrivalLagMs > 150;
                if (c.id == calCam) ui.fill(rf(20, y, 1900, y + 38), Color{0.06f, 0.09f, 0.15f}, 6);
                else if (warn) ui.fill(rf(20, y, 1900, y + 38), Color{0.13f, 0.1f, 0.04f}, 6);
                ui.fill(rf(20, y + 39, 1900, y + 40), line);
                auto cell = [&](int k, const std::wstring& s, Color col = colors::text, Font fo = Font::Mono) {
                    ui.text(s, rf(cx[k], y, cx[k + 1] - 8, y + 38), fo, col);
                };
                cell(0, c.name, colors::text, Font::Button);
                std::wstring res = on && c.stats.width ? std::to_wstring(c.stats.width) + L"×" + std::to_wstring(c.stats.height) : L"—";
                if (on && c.proxy && c.proxyStats.width) res += L" +proxy";
                cell(1, res);
                cell(2, on ? wfmt(L"%.2f", c.stats.decodeFps) : L"—", on && c.stats.decodeFps < 24 ? amber : colors::text);
                cell(3, on ? wfmt(L"%.1f Mb/s", c.stats.inputMbps + c.proxyStats.inputMbps) : L"—");
                cell(4, on && c.rttMs >= 0 ? wfmt(L"%.0f ms", c.rttMs) : L"—");
                cell(5, on && c.stats.arrivalLagMs >= 0 ? wfmt(L"+%.0f ms", c.stats.arrivalLagMs) : L"—", c.stats.arrivalLagMs > 150 ? amber : colors::text);
                const int lost = parseLost(c.stats.transport);
                cell(6, on && lost >= 0 ? std::to_wstring(lost) + L" paq." : L"—", lost > 100 ? amber : colors::text);
                cell(7, on && rssi ? (f > 4900 ? L"5 GHz " : L"2,4 GHz ") + std::to_wstring(rssi) : L"—", rssi < -75 && rssi ? amber : colors::text);
                const auto lv = levels.find(c.id);
                cell(8, lv == levels.end() || lv->second <= -80 ? L"muet" : wfmt(L"%.0f dB", lv->second));
                cell(9, bat >= 0 ? std::to_wstring(bat) + L" %" : L"—", bat >= 0 && bat < 20 ? amber : colors::text);
                cell(10, c.main->isoOn() ? L"Oui" : L"Non", colors::text, Font::Body);
                const bool isPgm = i == pgm, isPvw = cfg.pro && i == pvw;
                cell(11, !on ? L"Déconnectée" : isPgm ? L"PGM" : isPvw ? L"PVW" : warn ? L"ALERTE" : L"Disponible", !on ? colors::dim : isPgm ? red : isPvw ? green : warn ? amber : colors::text, Font::Button);
            }

            // ---- régie
            card(kVRegie);
            wchar_t host[64] = L"";
            DWORD hl = 64;
            GetComputerNameW(host, &hl);
            label(L"RÉGIE · " + upper(host), 30, 474);
            MEMORYSTATUSEX ms{sizeof ms};
            GlobalMemoryStatusEx(&ms);
            double vramUse = -1, vramBudget = -1;
            {
                ComPtr<IDXGIAdapter3> a3;
                DXGI_QUERY_VIDEO_MEMORY_INFO vi{};
                ComPtr<IDXGIDevice> dd;
                ComPtr<IDXGIAdapter> ad;
                if (SUCCEEDED(gpu.device.As(&dd)) && SUCCEEDED(dd->GetAdapter(&ad)) && SUCCEEDED(ad.As(&a3)) &&SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vi))) {
                    vramUse = double(vi.CurrentUsage) / 1048576.0;
                    vramBudget = double(vi.Budget) / 1048576.0;
                }
            }
            int decMain = 0, decProxy = 0;
            double inMbps = 0;
            for (int i : camIdx) {
                const Camera& c = cams[size_t(i)];
                if (c.stats.connected) { ++decMain; inMbps += c.stats.inputMbps; }
                if (c.proxy && c.proxyStats.connected) { ++decProxy; inMbps += c.proxyStats.inputMbps; }
            }
            double outMbps = 0;
            for (size_t i = 0; i < live.size(); ++i) if (live[i]) outMbps += liveSt[i].mbps;
            const double memUsed = double(ms.ullTotalPhys - ms.ullAvailPhys) / 1073741824.0, memTot = double(ms.ullTotalPhys) / 1073741824.0;
            auto tile = [&](int k, const std::wstring& head, const std::wstring& val, float bar, Color vc = colors::text) {
                const RECT t = supTile(k);
                ui.fill(rf(t), Color{0.07f, 0.075f, 0.09f}, 10);
                ui.frame(rf(t), line, 1.f, 10);
                ui.text(head, rf(float(t.left) + 16, float(t.top) + 10, float(t.right) - 8, float(t.top) + 36), Font::Label, colors::dim);
                ui.text(val, rf(float(t.left) + 16, float(t.top) + 38, float(t.right) - 8, float(t.top) + 80), Font::MonoBig, vc);
                if (bar >= 0) {
                    ui.fill(rf(float(t.left) + 16, float(t.bottom) - 18, float(t.right) - 16, float(t.bottom) - 12), Color{0.14f, 0.15f, 0.18f}, 3);
                    ui.fill(rf(float(t.left) + 16, float(t.bottom) - 18, float(t.left) + 16 + (float(t.right - t.left) - 32) * std::clamp(bar, 0.f, 1.f), float(t.bottom) - 12), bar > 0.85f ? red : blue, 3);
                }
            };
            tile(0, L"CPU", wfmt(L"%.0f %%", cpu), float(cpu / 100));
            tile(1, L"MÉMOIRE GPU", vramUse >= 0 ? wfmt(L"%.0f Mo", vramUse) : L"—", vramBudget > 0 ? float(vramUse / vramBudget) : -1.f);
            tile(2, L"MÉMOIRE", wfmt(L"%.1f / %.0f Go", memUsed, memTot), float(memUsed / memTot));
            tile(3, L"ENCODEUR PGM", rec.encoding() ? L"actif" : L"arrêté", -1, rec.encoding() ? green : colors::dim);
            tile(4, L"DÉCODEURS ACTIFS", std::to_wstring(decMain) + L" + " + std::to_wstring(decProxy) + L" proxy", -1);
            tile(5, L"IMAGES PERDUES", std::to_wstring(lateFrames), -1, lateFrames > 30 ? amber : colors::text);
            tile(6, L"ENTRANT LAN", wfmt(L"%.1f Mb/s", inMbps), -1);
            tile(7, L"SORTANT INTERNET", liveCount() ? wfmt(L"%.1f Mb/s", outMbps) : L"—", -1);
            tile(8, L"LATENCE SRT", std::to_wstring(opt.latencyMs) + L" ms", -1);
            const auto secsRec = rec.active() ? std::chrono::duration_cast<std::chrono::seconds>(tnow - rec.started).count() : -1;
            const auto secsLive = liveCount() ? std::chrono::duration_cast<std::chrono::seconds>(tnow - liveStarted).count() : -1;
            tile(9, L"DIRECT · REC", (secsLive >= 0 ? hms(secsLive) : std::wstring(L"—")) + L" · " + (secsRec >= 0 ? hms(secsRec) : std::wstring(L"—")), -1);

            // ---- graphe : retard à l'arrivée par caméra, 10 dernières minutes
            label(L"RETARD À L'ARRIVÉE PAR CAMÉRA — 10 DERNIÈRES MINUTES (0 = le meilleur moment observé)", 30, 744, 1180);
            ui.fill(rf(kVChart), Color{0.025f, 0.03f, 0.038f}, 8);
            ui.frame(rf(kVChart), line, 1.f, 8);
            const float gx0 = float(kVChart.left) + 10, gx1 = float(kVChart.right) - 120, gy0 = float(kVChart.top) + 14, gy1 = float(kVChart.bottom) - 14;
            float vmax = 100;
            for (int i : camIdx) for (float v : lagHist[cams[size_t(i)].id]) vmax = std::max(vmax, v);
            vmax = std::ceil(vmax / 50) * 50;
            for (int g = 1; g <= 3; ++g) {
                const float yy = gy1 - (gy1 - gy0) * float(g) / 4;
                ui.fill(rf(gx0, yy, gx1, yy + 1), Color{0.1f, 0.11f, 0.13f});
                ui.text(wfmt(L"%.0f ms", vmax * float(g) / 4), rf(gx0 + 4, yy - 24, gx0 + 120, yy), Font::Mono, colors::dim);
            }
            static const Color pal[6] = {{0.4f, 0.6f, 1.f, 1}, {0.98f, 0.66f, 0.15f, 1}, {0.3f, 0.85f, 0.5f, 1}, {0.85f, 0.45f, 0.95f, 1}, {0.95f, 0.4f, 0.4f, 1}, {0.4f, 0.9f, 0.9f, 1}};
            for (size_t r = 0; r < camIdx.size() && r < 6; ++r) {
                const auto& h = lagHist[cams[size_t(camIdx[r])].id];
                const Color col = pal[r];
                float px = -1, py = -1, ly = -1;
                for (size_t j = 0; j < h.size(); ++j) {
                    if (h[j] < 0) { px = -1; continue; }
                    const float xx = gx1 - float(h.size() - 1 - j) * (gx1 - gx0) / 599.f;
                    const float yy = gy1 - (gy1 - gy0) * std::min(1.f, h[j] / vmax);
                    if (px >= 0) ui.line(rf(px, py, xx, yy), col, 2.5f);
                    px = xx; py = yy; ly = yy;
                }
                if (ly >= 0) ui.text(cams[size_t(camIdx[r])].name, rf(gx1 + 8, ly - 14, float(kVChart.right) - 6, ly + 14), Font::Mono, col);
            }
            if (camIdx.empty()) ui.text(L"Les courbes apparaissent dès qu'une caméra est connectée.", rf(kVChart), Font::Body, colors::dim, Align::Center);

            // ---- calibration
            card(kVCal);
            label(L"CALIBRATION A/V (GLASS-TO-GLASS)", 1260, 474, 600);
            ui.fill(rf(kVFlash), flashOn ? Color{1, 1, 1, 1} : calRun ? Color{0, 0, 0, 1} : Color{0.95f, 0.95f, 0.96f, 1}, 6);
            if (!calRun) {
                SYSTEMTIME st;
                GetLocalTime(&st);
                ui.text(wfmt(L"%02u:%02u.%03u", st.wMinute, st.wSecond, st.wMilliseconds), rf(kVFlash), Font::MonoBig, Color{0.05f, 0.05f, 0.06f, 1}, Align::Center);
            }
            ui.textBlock(calRun ? wfmt(L"Mesure en cours… %.0f s\nFlashs vus : ", std::max(0.0, 30 - ct)) + std::to_wstring(calVid.size()) + L" · bips entendus : " + std::to_wstring(calAud.size())
                                : L"Filmez ce carré en gros plan avec la caméra à tester. Zu fait clignoter le carré et sonner un bip chaque seconde, puis mesure quand ils reviennent dans l'image et le son reçus.",
                         rf(1512, 496, 1896, 628), Font::Small, calRun ? colors::text : colors::dim);
            const auto res = calRes.find(calCam);
            const std::wstring cn = ci >= 0 ? cams[size_t(ci)].name : L"—";
            auto resTile = [&](const RECT& t, const std::wstring& head, const std::wstring& val, const std::wstring& sub) {
                ui.fill(rf(t), Color{0.07f, 0.075f, 0.09f}, 10);
                ui.frame(rf(t), line, 1.f, 10);
                ui.text(head, rf(float(t.left) + 14, float(t.top) + 6, float(t.right) - 8, float(t.top) + 30), Font::Label, colors::dim);
                ui.text(val, rf(float(t.left) + 14, float(t.top) + 26, float(t.right) - 8, float(t.top) + 54), Font::MonoBig, colors::text);
                ui.text(sub, rf(float(t.left) + 14, float(t.top) + 56, float(t.right) - 8, float(t.bottom) - 2), Font::Small, colors::dim);
            };
            const bool have = res != calRes.end();
            resTile(kVLat, L"LATENCE " + cn, have && res->second.latMs >= 0 ? wfmt(L"%.0f ms", res->second.latMs) : L"— ms",
                    have ? (res->second.latMs >= 0 ? std::to_wstring(res->second.flashes) + L" flashs mesurés" : L"flash non détecté") : L"non mesurée");
            resTile(kVAv, L"DÉCALAGE A/V", have && res->second.avMs != -1 ? wfmt(L"%+.0f ms", res->second.avMs) : L"— ms",
                    have && res->second.avMs != -1 ? (res->second.avMs < 0 ? L"son en avance" : L"son en retard") : have ? L"bip non entendu" : L"non mesuré");
            button(kVCalCam, L"Caméra : " + cn, btn, colors::text, Font::Body);
            button(kVCalRun, calRun ? L"Arrêter" : L"Lancer la mesure (30 s)", calRun ? redDeep : Color{0.2f, 0.45f, 0.95f}, colors::text, Font::Button, calRun ? red : blue);
            button(kVCalApply, L"Appliquer", btn, have && res->second.avMs != -1 ? colors::text : colors::dim);

            // ---- journal
            card(kVLog);
            label(L"JOURNAL DES ÉVÉNEMENTS", 1260, 798);
            for (size_t k = 0; k < events.size() && k < 7; ++k) {
                const float yy = 830.f + float(k) * 32.f;
                ui.text(events[k].t, rf(1260, yy, 1360, yy + 30), Font::Mono, colors::dim);
                ui.text(events[k].s, rf(1366, yy, 1896, yy + 30), Font::Small, events[k].warn ? amber : colors::text);
            }
            if (events.empty()) ui.text(L"Rien pour l'instant.", rf(1260, 830, 1896, 862), Font::Small, colors::dim);
            ui.end();
            ++chromeCount;
            }
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            ComPtr<ID3D11Texture2D> back;
            swap->GetBuffer(0, IID_PPV_ARGS(&back));
            gpu.ctx->CopyResource(back.Get(), uiTex.Get());
            swap->Present(1, 0);
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }

        if (setView) {   // ================================================ RÉGLAGES (maquette 13)
            drawSettings();
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }
        if (repView) {   // ================================================ INSTANT REPLAY (maquette 11)
            const int ri = replayIndex(cams);
            const bool loaded = player && player->loaded() && ri >= 0;
            const bool onAir = ri >= 0 && pgm == ri;
            const double now = Source::replayClock();
            double t0, t1;
            repRange(t0, t1);
            const float bw = float(kRBar.right - kRBar.left);
            auto tToX = [&](double t) { return float(kRBar.left) + float(std::clamp((t - t0) / (t1 - t0), 0.0, 1.0)) * bw; };
            std::vector<int> lanes;
            for (int i = 0; i < n; ++i) if (!cams[size_t(i)].media && cams[size_t(i)].main) lanes.push_back(i);
            const int rc = indexById(cams, repCam);
            const std::wstring camName = selClip >= 0 && selClip < int(clips.size()) ? clips[size_t(selClip)].camName : rc >= 0 ? cams[size_t(rc)].name : L"—";
            ui.begin();
            ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
            ui.fill(rf(0, 0, W, 76), Color{0.055f, 0.06f, 0.07f});
            ui.fill(rf(0, 75, W, 76), line);
            button(kSBack, L"← Régie", btn, colors::text);
            ui.text(L"Instant Replay", rf(168, 0, 460, 76), Font::Normal, colors::text);
            if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(470, 0, 1100, 76), Font::Small, amber, Align::Center);
            else {
                size_t bytes = 0;
                for (int i : lanes) bytes += cams[size_t(i)].main->replayBytes();
                ui.text(wfmt(L"Mémoire tampon : 30 s par caméra · flux compressés en RAM (%.0f Mo pour ", double(bytes) / 1048576.0) + std::to_wstring(lanes.size()) +
                            (lanes.size() > 1 ? L" caméras)" : L" caméra)"),
                        rf(900, 0, 1900, 76), Font::Small, colors::dim, Align::Right);
            }

            // ---- lecteur
            card(kRMain);
            std::wstring head = L"REPLAY · " + camName;
            if (loaded) {
                if (selClip >= 0 && selClip < int(clips.size())) head += L" · " + clips[size_t(selClip)].name;
                else head += wfmt(L" · %.1f s", repIn - now);
                head += wfmt(L" → %.1f s", repOut - repIn) ;
            }
            label(head, 30, 92, 820);
            if (onAir) pill(860, 92, 200, 28, L"À L'ANTENNE", redDeep, colors::text, red);
            else if (loaded) pill(860, 92, 200, 28, player->paused ? L"EN PAUSE" : L"PRÉVISUALISATION", greenDeep, colors::text, green);
            pill(1068, 92, 64, 28, wfmt(L"%.0f %%", repSpeed * 100), btn, colors::text, line);
            ui.fill(rf(kRVideo), Color{0.02f, 0.02f, 0.025f}, 4);
            ui.frame(rf(float(kRVideo.left) - 2, float(kRVideo.top) - 2, float(kRVideo.right) + 2, float(kRVideo.bottom) + 2), onAir ? red : loaded ? green : line, 2, 5);
            if (!loaded)
                ui.textBlock(lanes.empty() ? L"Aucune caméra connectée.\nLe tampon enregistre en continu les 30 dernières secondes de chaque caméra."
                                           : L"Choisissez -5 s, -10 s, -15 s ou -30 s, ou cliquez sur la frise d'une caméra.\nLe tampon garde en continu les 30 dernières secondes de chaque caméra.",
                             rf(float(kRVideo.left) + 160, float(kRVideo.top) + 250, float(kRVideo.right) - 160, float(kRVideo.bottom) - 200), Font::Body, colors::dim);
            // frise : -30 s … DIRECT, extrait en vert, tête de lecture blanche
            ui.text(selClip >= 0 ? L"début" : L"-30 s", rf(30, float(kRBar.top) - 6, 96, float(kRBar.bottom) + 6), Font::Mono, colors::dim);
            ui.text(selClip >= 0 ? L"fin" : L"DIRECT", rf(1064, float(kRBar.top) - 6, 1132, float(kRBar.bottom) + 6), Font::Mono, selClip >= 0 ? colors::dim : red, Align::Right);
            ui.fill(rf(float(kRBar.left), float(kRBar.top) + 6, float(kRBar.right), float(kRBar.bottom) - 6), Color{0.1f, 0.11f, 0.13f}, 5);
            if (loaded) {
                const float xi = tToX(repIn), xo = tToX(repOut);
                ui.fill(rf(xi, float(kRBar.top) + 6, xo, float(kRBar.bottom) - 6), Color{0.12f, 0.4f, 0.22f}, 3);
                ui.fill(rf(xi - 3, float(kRBar.top) - 2, xi + 3, float(kRBar.bottom) + 2), green, 2);
                ui.fill(rf(xo - 3, float(kRBar.top) - 2, xo + 3, float(kRBar.bottom) + 2), green, 2);
                const float xp = tToX(player->position());
                ui.fill(rf(xp - 1.5f, float(kRBar.top) - 6, xp + 1.5f, float(kRBar.bottom) + 6), colors::text);
            }
            button(kRIn, L"Entrée  [I]", btn, loaded ? colors::text : colors::dim);
            button(kROut, L"Sortie  [O]", btn, loaded ? colors::text : colors::dim);
            ui.fill(rf(418, 796, 420, 826), line);
            label(L"VITESSE", 430, 798, 80);
            for (int k = 0; k < 4; ++k) {
                const bool on = std::fabs(repSpeed - kRepSpeeds[k]) < 0.01f;
                button(repSpeedBtn(k), wfmt(L"%.0f %%", kRepSpeeds[k] * 100), on ? blueDeep : btn, colors::text, Font::Button, on ? blue : line);
            }
            ui.text(L"Ralenti fluide en 50/60 i/s", rf(888, 792, 1132, 830), Font::Small, colors::dim);

            // ---- tampons des caméras
            card(kRBuf);
            label(L"TAMPONS DES CAMÉRAS — 30 DERNIÈRES SECONDES", 30, 856, 700);
            const float lh = std::min(40.f, 150.f / float(std::max<size_t>(1, lanes.size())));
            for (size_t l = 0; l < lanes.size(); ++l) {
                const Camera& c = cams[size_t(lanes[l])];
                const float ly = 884.f + float(l) * lh;
                const bool sel = c.id == repCam && selClip < 0, air = lanes[l] == pgm || (onAir && c.id == repReturnId);
                ui.text(c.name, rf(30, ly, kRLaneX0 - 10, ly + lh - 4), Font::Label, sel ? green : air ? red : colors::text);
                const D2D1_RECT_F lr = rf(kRLaneX0, ly + 3, kRLaneX1, ly + lh - 5);
                ui.fill(lr, sel ? Color{0.05f, 0.12f, 0.08f} : Color{0.07f, 0.075f, 0.09f}, 5);
                const double old = c.main->replayOldest();
                if (old > 0 && old > now - Source::kReplaySeconds) {   // tampon pas encore plein
                    const float xe = kRLaneX0 + float((old - (now - Source::kReplaySeconds)) / Source::kReplaySeconds) * (kRLaneX1 - kRLaneX0);
                    ui.fill(rf(kRLaneX0, ly + 3, xe, ly + lh - 5), Color{0.03f, 0.03f, 0.035f}, 5);
                }
                for (int s = 1; s < 30; ++s) {
                    const float gx = kRLaneX0 + float(s) * (kRLaneX1 - kRLaneX0) / 30.f;
                    ui.fill(rf(gx, ly + 3, gx + 1, ly + lh - 5), Color{0.12f, 0.13f, 0.15f});
                }
                if (sel && loaded) {
                    auto lx = [&](double t) { return kRLaneX0 + float(std::clamp((t - (now - Source::kReplaySeconds)) / Source::kReplaySeconds, 0.0, 1.0)) * (kRLaneX1 - kRLaneX0); };
                    ui.fill(rf(lx(repIn), ly + 3, lx(repOut), ly + lh - 5), Color{0.1f, 0.35f, 0.2f, 0.8f}, 3);
                }
                ui.frame(lr, sel ? green : air ? Color{0.5f, 0.15f, 0.17f} : line, 1.f, 5);
                auto& mk = repMarks[c.id];
                mk.erase(std::remove_if(mk.begin(), mk.end(), [&](double m) { return m < now - Source::kReplaySeconds; }), mk.end());
                for (double m : mk) {
                    const float mx = kRLaneX0 + float((m - (now - Source::kReplaySeconds)) / Source::kReplaySeconds) * (kRLaneX1 - kRLaneX0);
                    ui.fill(rf(mx - 3, ly + 7, mx + 3, ly + lh - 9), amber, 2);
                }
            }
            ui.text(L"Repères orange : touche M (aussi depuis la régie). Clic sur un repère : extrait de 6 s autour. Espace : pause.",
                    rf(30, 1036, 1140, 1064), Font::Small, colors::dim);

            // ---- replay instantané
            card(kRQuick);
            label(L"REPLAY INSTANTANÉ", 1180, 92);
            for (int k = 0; k < 4; ++k) {
                const bool on = repBack == kRepBacks[k] && selClip < 0 && loaded;
                button(repBackBtn(k), L"-" + std::to_wstring(kRepBacks[k]) + L" s", on ? blueDeep : Color{0.07f, 0.08f, 0.1f}, colors::text, Font::Large, on ? blue : line);
            }
            button(kRAir, onAir ? L"REPLAY À L'ANTENNE" : L"DIFFUSER LE REPLAY  [Entrée]", onAir ? redDeep : red, colors::text, Font::Large, red);
            button(kRLive, L"RETOUR AU DIRECT", Color{0.07f, 0.08f, 0.1f}, onAir ? colors::text : colors::dim, Font::Large, onAir ? colors::text : line);
            auto check = [&](const RECT& r, const wchar_t* t, bool on) {
                const RECT b{r.left, r.top + 6, r.left + 24, r.top + 30};
                ui.fill(rf(b), on ? blue : ui_colors::field, 5);
                ui.frame(rf(b), on ? blue : line, 1.5f, 5);
                if (on) ui.text(L"✓", rf(b), Font::Small, colors::text, Align::Center);
                ui.text(t, rf(float(r.left) + 36, float(r.top), float(r.right), float(r.bottom)), Font::Body, colors::text);
            };
            check(kRBadge, L"Habillage « REPLAY » + transition à l'entrée et à la sortie", repBadge);
            check(kRAuto, L"Retour automatique au direct à la fin de l'extrait", repAuto);

            // ---- clips enregistrés
            card(kRClips);
            label(L"CLIPS ENREGISTRÉS", 1180, 598);
            button(kRSave, L"Sauver le clip", btn, loaded ? colors::text : colors::dim);
            for (int i = 0; i < int(clips.size()) && i < kClipMax; ++i) {
                const RECT r = clipRow(i);
                const ReplayClip& c = clips[size_t(i)];
                const bool sel = i == selClip;
                ui.fill(rf(r), sel ? blueDeep : Color{0.07f, 0.075f, 0.09f}, 8);
                if (sel) ui.frame(rf(r), blue, 2.f, 8);
                ui.text(c.name + L" · " + c.camName, rf(float(r.left) + 14, float(r.top), float(r.right) - 90, float(r.bottom)), Font::Body, colors::text);
                ui.text(mmss(c.out - c.in), rf(float(r.right) - 90, float(r.top), float(r.right) - 14, float(r.bottom)), Font::Mono, colors::dim, Align::Right);
            }
            if (clips.empty())
                ui.text(L"Aucun clip pour l'instant.", rf(1180, 646, 1890, 694), Font::Body, colors::dim);
            ui.textBlock(L"Les clips sont copiés sans réencodage dans Documents\\Zu\\Replays et apparaissent dans la bibliothèque Médias. Double-clic : à l'antenne.",
                         rf(1180, 990, 1890, 1060), Font::Small, colors::dim);
            ui.end();
            ++chromeCount;
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            if (loaded && pgmFrames[size_t(ri)]) comp.blit(*pgmFrames[size_t(ri)], uiTex.Get(), kRVideo);
            over.begin();
            if (loaded) {
                const D2D1_RECT_F b = rf(float(kRVideo.left), float(kRVideo.top), float(kRVideo.left) + 70, float(kRVideo.top) + 34);
                over.fill(b, onAir ? red : green, 4);
                over.text(onAir ? L"PGM" : L"PVW", b, Font::Button, colors::text, Align::Center);
                if (repBadge) {
                    const float w = over.measure(L"REPLAY", Font::Large) + 36;
                    const D2D1_RECT_F rb = rf(float(kRVideo.right) - 24 - w, float(kRVideo.bottom) - 70, float(kRVideo.right) - 24, float(kRVideo.bottom) - 22);
                    over.fill(rb, Color{0.03f, 0.035f, 0.045f, 0.88f}, 6);
                    over.text(L"REPLAY", rb, Font::Large, colors::text, Align::Center);
                }
            }
            over.end();
            {
                ComPtr<ID3D11Texture2D> back;
                swap->GetBuffer(0, IID_PPV_ARGS(&back));
                gpu.ctx->CopyResource(back.Get(), uiTex.Get());
                swap->Present(1, 0);
            }
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }

        if (macView) {   // ================================================ MACROS & RACCOURCIS (maquette 12)
            if (cfg.macros.empty()) cfg.defaultMacros();
            selMac = std::clamp(selMac, 0, int(cfg.macros.size()) - 1);
            const MacroDef& mac = cfg.macros[size_t(selMac)];
            ui.begin();
            ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
            ui.fill(rf(0, 0, W, 76), Color{0.055f, 0.06f, 0.07f});
            ui.fill(rf(0, 75, W, 76), line);
            button(kSBack, L"← Régie", btn, colors::text);
            ui.text(L"Macros & raccourcis", rf(168, 0, 500, 76), Font::Normal, colors::text);
            if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(520, 0, 1420, 76), Font::Small, amber, Align::Center);
            button(kKTest, macRun >= 0 ? L"■ Arrêter la macro" : L"Tester la macro", macRun >= 0 ? redDeep : btn, colors::text, Font::Button, macRun >= 0 ? red : line);
            button(kKSave, L"Enregistrer", Color{0.2f, 0.45f, 0.95f}, colors::text, Font::Button, blue);

            // ---- liste des macros
            card(kKList);
            label(L"MACROS DU PROJET", 30, 96, 300);
            for (int i = 0; i < int(cfg.macros.size()) && i < kMacMax; ++i) {
                const RECT r = macRow(i);
                const auto& m = cfg.macros[size_t(i)];
                const bool sel = i == selMac, run = i == macRun;
                if (sel || run) {
                    ui.fill(rf(r), run ? Color{0.06f, 0.16f, 0.1f} : blueDeep, 8);
                    ui.frame(rf(r), run ? green : blue, 2.f, 8);
                }
                ui.text((run ? L"▶ " : L"") + m.name, rf(float(r.left) + 16, float(r.top), float(r.right) - 70, float(r.bottom)), Font::Body, colors::text);
                if (m.key) {
                    const RECT k{r.right - 62, r.top + 10, r.right - 12, r.bottom - 10};
                    ui.frame(rf(k), line, 1.5f, 6);
                    ui.text(keyName(m.key), rf(k), Font::Mono, colors::text, Align::Center);
                }
            }
            button(kKNew, L"+ Nouvelle macro", btn, colors::text);

            // ---- macro choisie
            card(kKMain);
            label(L"MACRO", 372, 96);
            field(kKName, mac.name, focus == 90, Font::Large);
            const double d = macDuration(mac);
            ui.text(std::to_wstring(mac.steps.size()) + (mac.steps.size() > 1 ? L" étapes" : L" étape") + (d > 0 ? wfmt(L" · durée ≈ %.0f s", d) : std::wstring()) +
                        L" · s'arrête proprement si interrompue (Échap)",
                    rf(910, 122, 1480, 178), Font::Small, colors::dim, Align::Right);
            const int ns = int(mac.steps.size());
            for (int i = 0; i < ns && i < kStepMax; ++i) {
                const MacroStep& s = mac.steps[size_t(i)];
                const RECT r = stepRow(i);
                const bool cur = macRun == selMac && int(macStep) - 1 == i;
                const bool doneS = macRun == selMac && i < int(macStep) - 1;
                ui.fill(rf(r), cur ? Color{0.06f, 0.14f, 0.09f} : Color{0.07f, 0.075f, 0.09f}, 10);
                ui.frame(rf(r), cur ? green : line, cur ? 2.f : 1.f, 10);
                const RECT nr = stepNum(i);
                ui.fill(rf(nr), Color{0.14f, 0.15f, 0.18f}, 18);
                ui.text(doneS ? L"✓" : std::to_wstring(i + 1), rf(nr), Font::Button, doneS ? green : colors::text, Align::Center);
                const RECT b = stepBadge(i);
                const Color bc = kStepColors[s.type];
                ui.fill(rf(b), Color{bc.r * 0.18f, bc.g * 0.18f, bc.b * 0.18f, 1}, 6);
                ui.text(kStepNames[s.type], rf(b), Font::Button, bc, Align::Center);
                ui.text(stepText(s), rf(stepDesc(i)), Font::Body, colors::text);
                ui.text(stepValue(s), rf(stepVal(i)), Font::Mono, colors::dim, Align::Right);
                ui.text(L"✕", rf(stepDel(i)), Font::Small, colors::dim, Align::Center);
            }
            const RECT addR{372, 196 + std::min(ns, kStepMax) * 62 + 8, 640, 196 + std::min(ns, kStepMax) * 62 + 54};
            if (ns < kStepMax) button(addR, L"+ Ajouter une action", btn, colors::text);
            ui.textBlock(L"Clic sur l'étiquette : type d'action · sur le texte : la cible (source, média, voie, titre) · sur la valeur : niveau, durée · sur le numéro : monter d'un cran. "
                         L"Une étape attend la fin de la transition précédente.",
                         rf(372, 1000, 1236, 1062), Font::Small, colors::dim);
            button(kKDelMac, L"Supprimer la macro", Color{0.22f, 0.08f, 0.09f}, Color{1, 0.6f, 0.6f, 1}, Font::Button, Color{0.4f, 0.15f, 0.15f});

            // ---- déclencheurs
            card(kKTrig);
            label(L"DÉCLENCHEURS DE « " + mac.name + L" »", 1528, 96, 370);
            ui.text(L"Clavier", rf(1528, 120, 1800, 160), Font::Body, colors::text);
            ui.fill(rf(kKKey), ui_colors::field, 6);
            ui.frame(rf(kKKey), blue, 1.5f, 6);
            ui.text(keyName(mac.key), rf(kKKey), Font::Mono, colors::text, Align::Center);
            ui.text(L"Bouton de la barre MACROS (3 premières)", rf(1528, 168, 1890, 200), Font::Small, selMac < 3 ? green : colors::dim);
            const wchar_t* soon[4][2] = {{L"MIDI", L"à venir"}, {L"Télécommande", L"à venir"}, {L"Companion / Stream Deck", L"à venir"}, {L"Programmé", L"à venir"}};
            for (int k = 0; k < 4; ++k) {
                ui.text(soon[k][0], rf(1528, 214 + k * 46, 1800, 254 + k * 46), Font::Body, colors::dim);
                ui.text(soon[k][1], rf(1700, 214 + k * 46, 1890, 254 + k * 46), Font::Small, colors::dim, Align::Right);
            }

            // ---- raccourcis
            card(kKShort);
            label(L"RACCOURCIS DE LA RÉGIE", 1528, 444, 360);
            const wchar_t* sc[][2] = {{L"1 – 9", L"Source en PREVIEW"}, {L"Ctrl + 1 – 9", L"CUT direct"}, {L"Espace · Entrée", L"CUT · AUTO"},
                                      {L"B", L"Fondu au noir"}, {L"Ctrl + R", L"Démarrer / arrêter REC"}, {L"Ctrl + T", L"Titre à l'antenne / retiré"},
                                      {L"F1 – F4, F12", L"Macros"}, {L"F5 – F11", L"Scènes (PRO)"}, {L"E", L"Éditeur de scène"}, {L"Échap", L"Arrêter la macro"}};
            for (int k = 0; k < 10; ++k) {
                const float yy = 482.f + float(k) * 54.f;
                const float kw = ui.measure(sc[k][0], Font::Mono) + 20;
                ui.frame(rf(1528, yy + 6, 1528 + kw, yy + 40), line, 1.5f, 6);
                ui.text(sc[k][0], rf(1528, yy + 6, 1528 + kw, yy + 40), Font::Mono, colors::text, Align::Center);
                ui.text(sc[k][1], rf(1690, yy, 1900, yy + 46), Font::Small, colors::text);
            }
            ui.end();
            ++chromeCount;
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            {
                ComPtr<ID3D11Texture2D> back;
                swap->GetBuffer(0, IID_PPV_ARGS(&back));
                gpu.ctx->CopyResource(back.Get(), uiTex.Get());
                swap->Present(1, 0);
            }
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }

        if (titView) {   // ================================================ TITRES & HABILLAGE (maquette 05)
            const double pt = std::chrono::duration<double>(std::chrono::steady_clock::now() - prevT0).count();
            const double hold = cfg.holdS > 0 ? double(cfg.holdS) : 3.0;
            const double entry = cfg.tAnim == 2 ? 0.0 : 0.6, exitS = cfg.tAnim == 2 ? 0.0 : 0.4;
            const bool previewAnim = !titleOn && pt < entry + hold + exitS + 0.5;
            {
                ui.begin();
                ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
                ui.fill(rf(0, 0, W, 76), Color{0.055f, 0.06f, 0.07f});
                ui.fill(rf(0, 75, W, 76), line);
                button(kSBack, L"← Régie", btn, colors::text);
                ui.text(L"Titres & habillage", rf(168, 0, 460, 76), Font::Normal, colors::text);
                if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(470, 0, 1050, 76), Font::Small, amber, Align::Center);
                button(kTImport, L"Importer un modèle", btn, colors::text);
                button(kTExport, L"Exporter", btn, colors::text);
                const bool pend = pendingTitle == 1;
                button(kTPvw, pend ? L"En PVW ✓" : L"Afficher en PVW", pend ? greenDeep : Color{0.1f, 0.55f, 0.3f}, colors::text, Font::Button, green);
                button(kTAir, titleOn ? L"Retirer de l'antenne" : L"Afficher à l'antenne", titleOn ? redDeep : Color{0.86f, 0.2f, 0.22f}, colors::text, Font::Button, red);

                // ---- bibliothèque de modèles
                card(kTLib);
                label(L"BIBLIOTHÈQUE DE MODÈLES", 28, 96, 340);
                for (int k = 0; k < 6; ++k) {
                    const RECT r = tplTile(k);
                    const bool sel = cfg.tStyle == k;
                    ui.fill(rf(float(r.left) - 6, float(r.top) - 6, float(r.right) + 6, float(r.bottom) + 46), sel ? Color{0.08f, 0.13f, 0.25f} : Color{0.07f, 0.075f, 0.09f}, 10);
                    ui.frame(rf(float(r.left) - 6, float(r.top) - 6, float(r.right) + 6, float(r.bottom) + 46), sel ? blue : line, sel ? 2.f : 1.f, 10);
                    const float L = float(r.left), T = float(r.top), R = float(r.right), B = float(r.bottom);
                    const Color bandC = kTColors[cfg.tColor];
                    ui.fill(rf(L, T, R, B), Color{0.16f, 0.17f, 0.2f}, 6);
                    switch (k) {
                    case 0: ui.fill(rf(L + 12, B - 42, L + 110, B - 28), bandC); ui.fill(rf(L + 12, B - 28, L + 92, B - 20), Color{0.05f, 0.05f, 0.06f}); break;
                    case 1: ui.fill(rf(L, B - 40, R, B - 24), Color{0.95f, 0.95f, 0.96f}); ui.fill(rf(L, B - 40, L + 40, B - 24), bandC); break;
                    case 2: ui.fill(rf(L, B - 18, R, B - 6), Color{0.05f, 0.05f, 0.06f}); ui.fill(rf(L + 30, B - 13, R - 20, B - 11), Color{0.5f, 0.6f, 0.9f}); break;
                    case 3: ui.fill(rf(L + 12, T + 12, L + 80, T + 34), bandC); ui.textSized(L"12:00", rf(L + 12, T + 12, L + 80, T + 34), 15, true, tInk(cfg.tColor), Align::Center); break;
                    case 4: ui.frame(rf(L + 50, T + 34, R - 50, T + 66), Color{0.9f, 0.9f, 0.92f}, 2, 4); ui.textSized(L"05:00", rf(L + 50, T + 34, R - 50, T + 66), 17, true, colors::text, Align::Center); break;
                    default: ui.fill(rf(L, T, R, B), Color{0.04f, 0.045f, 0.07f}, 6); ui.fill(rf(L + 40, T + 44, R - 40, T + 54), Color{0.9f, 0.9f, 0.92f}); ui.fill(rf(L + 60, T + 62, R - 60, T + 67), Color{0.5f, 0.5f, 0.55f}); break;
                    }
                    ui.text(kTStyleNames[k], rf(L, B + 4, R, B + 40), Font::Body, colors::text);
                }
                ui.textBlock(L"Logo de chaîne et filigrane : panneau Couches de la régie (logo image ou texte, toujours au-dessus des titres).", rf(28, 660, 370, 760), Font::Small, colors::dim);
                ui.textBlock(L"Ctrl+T : afficher / retirer le titre depuis n'importe quel écran.", rf(28, 770, 370, 820), Font::Small, colors::dim);

                // ---- aperçu
                card(kTCard);
                ui.fill(rf(kTPrev), Color{0.02f, 0.02f, 0.025f}, 4);
                button(kTPlay, L"Lire l'animation", btn, colors::text);
                ui.fill(rf(kTLine), Color{0.12f, 0.13f, 0.16f}, 4);
                {
                    const double total = entry + hold + exitS;
                    const float x0 = float(kTLine.left), x1 = float(kTLine.right);
                    const float xe = x0 + float(entry / total) * (x1 - x0), xh = x0 + float((entry + hold) / total) * (x1 - x0);
                    ui.fill(rf(x0, float(kTLine.top), xe, float(kTLine.bottom)), blue, 4);
                    ui.fill(rf(xh - 2, float(kTLine.top) - 8, xh + 2, float(kTLine.bottom) + 8), amber);
                    if (previewAnim) {
                        const float xp = x0 + float(std::min(1.0, pt / total)) * (x1 - x0);
                        ui.fill(rf(xp - 2, float(kTLine.top) - 10, xp + 2, float(kTLine.bottom) + 10), colors::text);
                    }
                }
                ui.text(wfmt(L"entrée %.1f s · tenue %s · sortie %.1f s", entry, cfg.holdS ? (std::to_wstring(cfg.holdS) + L" s").c_str() : L"∞", exitS),
                        rf(1010, 722, 1496, 768), Font::Mono, colors::dim, Align::Right);

                // ---- données rapides
                card(kTData);
                label(L"DONNÉES RAPIDES — MÊME DESIGN, TEXTE DIFFÉRENT", 416, 812, 700);
                button(kTAddRow, L"+ Ligne", btn, colors::dim);
                button(kTCsv, L"Importer CSV", btn, colors::text);
                label(L"NOM", 416, 852);
                label(L"FONCTION", 808, 852);
                for (int i = 0; i < int(cfg.titles.size()) && i < kTRows; ++i) {
                    const auto& t = cfg.titles[size_t(i)];
                    const bool cur = t.name == cfg.titleName && t.role == cfg.titleRole;
                    const bool live = cur && titleOn;
                    field(tdName(i), t.name, focus == 10 + i * 2, Font::Small);
                    field(tdRole(i), t.role, focus == 11 + i * 2, Font::Small);
                    if (cur && focus != 10 + i * 2) ui.frame(rf(tdName(i)), blue, 1.5f, 8);
                    button(tdPvw(i), L"PVW", cur ? greenDeep : btn, cur ? green : colors::text, Font::Button, cur ? green : line);
                    button(tdAir(i), L"Antenne", live ? redDeep : btn, live ? red : colors::text, Font::Button, live ? red : line);
                }

                // ---- style
                card(kTStyle);
                label(L"STYLE · " + upper(kTStyleNames[cfg.tStyle]), 1544, 98, 360);
                const bool big = cfg.tStyle == 3 || cfg.tStyle == 4;
                ui.text(big ? L"Taille des chiffres" : cfg.tStyle == 2 ? L"Taille étiquette" : L"Taille nom", rf(1544, 148, 1712, 176), Font::Small, colors::dim);
                ui.text(cfg.tStyle == 2 ? L"Taille texte" : L"Taille fonction", rf(1726, 148, 1890, 176), Font::Small, colors::dim);
                auto stepper = [&](const RECT& r, const std::wstring& v) {
                    field(r, L"", false);
                    ui.text(L"−", rf(float(r.left), float(r.top), float(r.left) + 40, float(r.bottom)), Font::Button, colors::dim, Align::Center);
                    ui.text(v, rf(r), Font::Body, colors::text, Align::Center);
                    ui.text(L"+", rf(float(r.right) - 40, float(r.top), float(r.right), float(r.bottom)), Font::Button, colors::dim, Align::Center);
                };
                stepper(kTNameSz, std::to_wstring(cfg.tNameSz) + L" px");
                stepper(kTRoleSz, std::to_wstring(cfg.tRoleSz) + L" px");
                ui.text(L"Couleur du bandeau", rf(1544, 236, 1890, 264), Font::Small, colors::dim);
                for (int k = 0; k < 5; ++k) {
                    const RECT r = tSwatch(k);
                    ui.fill(rf(r), kTColors[k], 7);
                    ui.frame(rf(float(r.left) - 3, float(r.top) - 3, float(r.right) + 3, float(r.bottom) + 3), cfg.tColor == k ? colors::text : line, cfg.tColor == k ? 2.5f : 1.f, 9);
                }
                static const wchar_t* kPos[3] = {L"Bas gauche", L"Bas centre", L"Haut gauche"};
                static const wchar_t* kAnim[3] = {L"Volet gauche", L"Fondu", L"Coupe"};
                ui.text(L"Opacité du fond", rf(1544, 332, 1712, 360), Font::Small, colors::dim);
                ui.text(L"Position", rf(1726, 332, 1890, 360), Font::Small, colors::dim);
                field(kTBgBtn, std::to_wstring(cfg.tBg) + L" %", false);
                field(kTPosBtn, kPos[cfg.tPos], false);
                ui.text(L"Animation", rf(1544, 426, 1712, 454), Font::Small, colors::dim);
                ui.text(L"Durée", rf(1726, 426, 1890, 454), Font::Small, colors::dim);
                field(kTAnimBtn, kAnim[cfg.tAnim], false);
                field(kTHoldBtn, cfg.holdS ? std::to_wstring(cfg.holdS) + L" s puis sortie" : std::wstring(L"Jusqu'au retrait"), false, Font::Small);
                if (cfg.tStyle == 4) {
                    ui.text(L"Compte à rebours depuis", rf(1544, 520, 1890, 548), Font::Small, colors::dim);
                    field(kTCountBtn, cfg.tCount >= 3600 ? std::to_wstring(cfg.tCount / 3600) + L" h" : std::to_wstring(cfg.tCount / 60) + L" min", false);
                }
                const wchar_t* l1 = cfg.tStyle == 2 ? L"Texte qui défile" : cfg.tStyle == 4 ? L"Texte au-dessus (ex. « Début dans »)" : cfg.tStyle == 3 ? L"(non utilisé)" : L"Nom";
                const wchar_t* l2 = cfg.tStyle == 2 ? L"Étiquette (ex. INFOS)" : cfg.tStyle == 3 ? L"Lieu ou texte au-dessus de l'heure" : cfg.tStyle == 4 ? L"(non utilisé)" : L"Fonction";
                ui.text(l1, rf(1544, 622, 1890, 650), Font::Small, colors::dim);
                field(kTName, cfg.titleName, focus == 1, Font::Small);
                ui.text(l2, rf(1544, 706, 1890, 734), Font::Small, colors::dim);
                field(kTRole, cfg.titleRole, focus == 2, Font::Small);
                ui.fill(rf(1544, 812, 1890, 990), Color{0.06f, 0.09f, 0.16f}, 10);
                ui.frame(rf(1544, 812, 1890, 990), Color{0.15f, 0.25f, 0.45f}, 1.f, 10);
                ui.textBlock(L"Le titre est une couche de la régie. Une scène peut l'emporter avec elle (bouton « Afficher en PVW » en mode PRO), sinon il reste jusqu'à son retrait ou la fin de sa durée.",
                             rf(1560, 824, 1880, 984), Font::Small, Color{0.75f, 0.82f, 0.95f, 1});
                ui.end();
                ++chromeCount;
            }
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            // aperçu : image de la PREVIEW (PRO) ou du PROGRAM, puis le titre par-dessus
            const int srcI = n ? std::clamp(cfg.pro ? pvw : pgm, 0, n - 1) : -1;
            if (srcI >= 0 && tileFrames[size_t(srcI)]) comp.blit(*tileFrames[size_t(srcI)], uiTex.Get(), kTPrev);
            {
                float a = 1.f, e = 1.f;
                if (titleOn) a = titleA;
                else if (previewAnim) {
                    if (pt < entry) { e = cfg.tAnim == 0 ? float(pt / entry) : 1.f; a = cfg.tAnim == 1 ? float(pt / entry) : 1.f; }
                    else if (pt < entry + hold) a = 1.f;
                    else if (pt < entry + hold + exitS) a = float(1.0 - (pt - entry - hold) / exitS);
                    else a = 0.f;
                }
                const int pw = kTPrev.right - kTPrev.left;
                if (a > 0.01f) quad.draw(titleTex.Get(), uiTex.Get(), RECT{kTPrev.left, kTPrev.top, kTPrev.left + std::max(1, int(float(pw) * e)), kTPrev.bottom}, a, 0, 0, e, 1);
                if (logoA > 0 && !logo.texture) quad.draw(badgeTex.Get(), uiTex.Get(), kTPrev, logoA);
            }
            over.begin();
            {
                const bool live = titleOn;
                const std::wstring tag = live ? L"À L'ANTENNE" : srcI >= 0 ? (cfg.pro ? L"APERÇU SUR PVW · " : L"APERÇU SUR PGM · ") + cams[size_t(srcI)].name : L"APERÇU";
                const float w = over.measure(tag, Font::Button) + 24;
                over.fill(rf(float(kTPrev.left) + 10, float(kTPrev.top) + 10, float(kTPrev.left) + 10 + w, float(kTPrev.top) + 42), live ? red : Color{0, 0, 0, 0.65f}, 5);
                over.text(tag, rf(float(kTPrev.left) + 10, float(kTPrev.top) + 10, float(kTPrev.left) + 10 + w, float(kTPrev.top) + 42), Font::Button, colors::text, Align::Center);
            }
            over.end();
            {
                ComPtr<ID3D11Texture2D> back;
                swap->GetBuffer(0, IID_PPV_ARGS(&back));
                gpu.ctx->CopyResource(back.Get(), uiTex.Get());
                swap->Present(1, 0);
            }
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }

        if (medView) {   // ================================================ MÉDIAS & PLAYLISTS (maquette 10)
            const auto lib = medList(cams);
            int si = indexById(cams, selMed);
            if (si < 0 && !lib.empty()) { si = lib[0]; selMed = cams[size_t(si)].id; }
            VideoFileSource* sv = si >= 0 ? cams[size_t(si)].video : nullptr;
            {
                ui.begin();
                ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
                ui.fill(rf(0, 0, W, 76), Color{0.055f, 0.06f, 0.07f});
                ui.fill(rf(0, 75, W, 76), line);
                button(kSBack, L"← Régie", btn, colors::text);
                ui.text(L"Médias & playlists", rf(168, 0, 500, 76), Font::Normal, colors::text);
                if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(520, 0, 1620, 76), Font::Small, amber, Align::Center);
                else ui.text(L"Glissez des fichiers dans la fenêtre · double-clic sur un média : ajouté à la playlist · Espace : lecture / pause",
                             rf(520, 0, 1620, 76), Font::Small, colors::dim, Align::Center);
                button(kDImport, L"Importer des fichiers", btn, colors::text);

                // ---- bibliothèque
                card(kDLib);
                label(L"BIBLIOTHÈQUE", 30, 112, 160);
                const wchar_t* filters[4] = {L"Tout", L"Vidéos", L"Audio", L"Images"};
                for (int k = 0; k < 4; ++k)
                    button(medFilterBtn(k), filters[k], medFilter == k ? blueDeep : btn, colors::text, Font::Button, medFilter == k ? blue : line);
                if (lib.empty()) ui.textBlock(L"Aucun média. « Importer des fichiers » ou glissez des vidéos, sons (MP3, WAV…) et images dans la fenêtre.", rf(30, 160, 548, 260), Font::Body, colors::dim);
                for (int t = 0; t < int(lib.size()) && t < 8; ++t) {
                    const Camera& c = cams[size_t(lib[size_t(t)])];
                    const RECT r = medTile(t);
                    const bool isSel = c.id == selMed;
                    ui.fill(rf(r), Color{0.06f, 0.065f, 0.08f}, 6);
                    if (medKind(c) == 2) ui.text(L"♪", rf(r), Font::Large, colors::dim, Align::Center);
                    ui.frame(rf(float(r.left) - 2, float(r.top) - 2, float(r.right) + 2, float(r.bottom) + 2), isSel ? blue : line, isSel ? 2.5f : 1.f, 7);
                    std::wstring nm = c.name;
                    if (const auto dot = nm.find_last_of(L'.'); dot != std::wstring::npos) nm = nm.substr(0, dot);
                    ui.text(nm, rf(float(r.left), float(r.bottom) + 4, float(r.right), float(r.bottom) + 30), Font::Button, colors::text);
                    std::wstring ext = c.name.substr(c.name.find_last_of(L'.') + 1);
                    std::wstring meta = ext;
                    if (c.video && !c.video->audioOnly()) meta += c.video->hasAudio() ? L" · vidéo + son" : L" · vidéo";
                    else if (c.video) meta += L" · son";
                    else meta += L" · image";
                    ui.text(meta, rf(float(r.left), float(r.bottom) + 30, float(r.right), float(r.bottom) + 52), Font::Mono, colors::dim);
                }
                if (lib.size() > 8) ui.text(L"+ " + std::to_wstring(lib.size() - 8) + L" autres médias (filtrez par type)", rf(30, 1030, 548, 1060), Font::Small, colors::dim);

                // ---- lecteur
                card(kDPlayer);
                const bool onPgm = si >= 0 && si == pgm, onPvw = si >= 0 && cfg.pro && si == pvw;
                label(L"LECTEUR · " + (si >= 0 ? cams[size_t(si)].name : std::wstring(L"—")), 596, 96, 600);
                if (si >= 0) {
                    const std::wstring st = onPgm ? L"À L'ANTENNE" : onPvw ? L"EN PVW" : L"PRÊT";
                    const float w = ui.measure(st, Font::Button) + 24;
                    ui.fill(rf(1378 - w, 92, 1378, 122), onPgm ? red : onPvw ? green : btn, 6);
                    ui.text(st, rf(1378 - w, 92, 1378, 122), Font::Button, onPvw && !onPgm ? Color{0.03f, 0.1f, 0.05f, 1} : colors::text, Align::Center);
                }
                ui.fill(rf(kDVideo), Color{0.02f, 0.02f, 0.025f}, 4);
                ui.frame(rf(float(kDVideo.left) - 2, float(kDVideo.top) - 2, float(kDVideo.right) + 2, float(kDVideo.bottom) + 2), onPgm ? red : onPvw ? green : line, 2, 5);
                if (si >= 0 && cams[size_t(si)].video && cams[size_t(si)].video->audioOnly())
                    ui.text(L"♪  " + cams[size_t(si)].name, rf(kDVideo), Font::Large, colors::dim, Align::Center);
                const double dur = sv ? sv->durationS() : 0, pos = sv ? sv->positionS() : 0;
                ui.text(sv ? mmss(pos) : L"—", rf(596, float(kDBar.top), 684, float(kDBar.bottom)), Font::MonoBig, colors::text);
                ui.fill(rf(float(kDBar.left), float(kDBar.top) + 13, float(kDBar.right), float(kDBar.top) + 19), Color{0.12f, 0.13f, 0.16f}, 3);
                if (dur > 0) {
                    const float px = float(kDBar.left) + float(std::clamp(pos / dur, 0.0, 1.0)) * float(kDBar.right - kDBar.left);
                    ui.fill(rf(float(kDBar.left), float(kDBar.top) + 13, px, float(kDBar.top) + 19), blue, 3);
                    ui.fill(rf(px - 9, float(kDBar.top) + 6, px + 9, float(kDBar.top) + 26), Color{0.85f, 0.87f, 0.9f}, 4);
                }
                ui.text(sv ? L"-" + mmss(dur - pos) : L"", rf(1296, float(kDBar.top), 1380, float(kDBar.bottom)), Font::MonoBig, amber, Align::Right);
                const bool playing = sv && !sv->paused() && !sv->ended();
                const wchar_t* icons[5] = {L"⏮", L"«", playing ? L"❚❚" : L"▶", L"»", L"⏭"};
                for (int k = 0; k < 5; ++k) {
                    const RECT b = medBtn(k);
                    const float rad = float(b.right - b.left) / 2;
                    ui.fill(rf(b), k == 2 ? blue : btn, rad);
                    if (k != 2) ui.frame(rf(b), line, 1.5f, rad);
                    ui.text(icons[k], rf(b), k == 2 ? Font::Large : Font::Button, colors::text, Align::Center);
                }
                ui.fill(rf(1156, 640, 1158, 688), line);
                button(kDLaunch, onPgm ? L"À l'antenne" : L"Lancer à l'antenne", onPgm ? redDeep : btn, onPgm ? red : colors::text, Font::Button, onPgm ? red : line);

                card(kDInfo);
                label(L"FICHIER", 596, 756);
                if (si >= 0) {
                    const Camera& c = cams[size_t(si)];
                    ui.textBlock(c.path.empty() ? c.name : c.path, rf(596, 780, 1378, 840), Font::Mono, colors::text);
                    std::wstring info;
                    if (!c.video) info = L"Image fixe : reste à l'écran tant qu'elle est à l'antenne.";
                    else {
                        info = L"Durée " + mmss(c.video->durationS()) + (c.video->audioOnly() ? L" · fichier son (image noire à l'antenne)" : c.video->hasAudio() ? L" · vidéo avec son" : L" · vidéo sans son");
                        info += c.video->loop ? L" · en boucle" : L" · s'arrête à la fin";
                    }
                    ui.text(info, rf(596, 846, 1378, 876), Font::Body, colors::dim);
                    if (c.video && c.video->hasAudio()) {
                        MixerInput& mi = mediaCh(c);
                        ui.text(L"Son dans le mélangeur : voie « " + mi.label + L" » · " + dbText(mi.meterDb) + L" dBFS", rf(596, 880, 1378, 910), Font::Body, colors::dim);
                    }
                }
                ui.textBlock(L"Astuce : préparez la playlist avant la production, puis « Lancer à l'antenne » sur le premier élément. Avec la lecture automatique, chaque vidéo enchaîne sur la suivante avec la transition AUTO du projet.",
                             rf(596, 940, 1378, 1056), Font::Small, colors::dim);

                // ---- playlist
                card(kDPl);
                label(L"PLAYLIST DU PROJET", 1426, 98, 300);
                ui.text(std::to_wstring(cfg.playlist.size()) + L" élément" + (cfg.playlist.size() > 1 ? L"s" : L""), rf(1700, 92, 1890, 120), Font::Small, colors::dim, Align::Right);
                for (int k = 0; k < int(cfg.playlist.size()) && k < kPlMax; ++k) {
                    const RECT r = plRow(k);
                    const int i = indexByPath(cams, cfg.playlist[size_t(k)]);
                    const bool cur = k == plIdx && i >= 0 && i == pgm;
                    const bool isSel = i >= 0 && cams[size_t(i)].id == selMed;
                    ui.fill(rf(r), cur ? Color{0.05f, 0.11f, 0.07f} : Color{0.07f, 0.075f, 0.09f}, 8);
                    ui.frame(rf(r), cur ? green : isSel ? blue : line, cur || isSel ? 2.f : 1.f, 8);
                    ui.text(k > 0 ? L"↑" : L"", rf(float(r.left) + 4, float(r.top), float(r.left) + 30, float(r.bottom)), Font::Small, colors::dim, Align::Center);
                    ui.text(std::to_wstring(k + 1), rf(float(r.left) + 30, float(r.top), float(r.left) + 54, float(r.bottom)), Font::Mono, cur ? green : colors::dim);
                    std::wstring nm = i >= 0 ? cams[size_t(i)].name : L"(fichier absent) " + cfg.playlist[size_t(k)].substr(cfg.playlist[size_t(k)].find_last_of(L"\\/") + 1);
                    ui.text(nm, rf(float(r.left) + 56, float(r.top), float(r.right) - 110, float(r.bottom)), Font::Body, i >= 0 ? colors::text : amber);
                    if (i >= 0 && cams[size_t(i)].video) ui.text(mmss(cams[size_t(i)].video->durationS()), rf(float(r.right) - 110, float(r.top), float(r.right) - 44, float(r.bottom)), Font::Mono, cur ? green : colors::dim, Align::Right);
                    ui.text(L"✕", rf(float(r.right) - 40, float(r.top), float(r.right), float(r.bottom)), Font::Small, colors::dim, Align::Center);
                }
                {
                    const RECT r = plRow(std::min<int>(int(cfg.playlist.size()), kPlMax));
                    ui.frame(rf(r), line, 1.f, 8);
                    ui.text(L"+ Ajouter le média choisi", rf(r), Font::Button, colors::text, Align::Center);
                }
                label(L"LECTURE", 1426, 628);
                auto check = [&](const RECT& r, const wchar_t* t, bool on) {
                    const RECT b{r.left, r.top + 6, r.left + 24, r.top + 30};
                    ui.fill(rf(b), on ? blue : ui_colors::field, 5);
                    ui.frame(rf(b), on ? blue : line, 1.5f, 5);
                    if (on) ui.text(L"✓", rf(b), Font::Small, colors::text, Align::Center);
                    ui.text(t, rf(float(r.left) + 36, float(r.top), float(r.right), float(r.bottom)), Font::Body, colors::text);
                };
                check(plOpt(0), L"Lecture automatique de l'élément suivant", cfg.plAuto);
                check(plOpt(1), L"Playlist en boucle", cfg.plLoop);
                ui.text(L"À la fin de la playlist", rf(1426, 756, 1890, 786), Font::Small, colors::dim);
                field(kDPlEnd, cfg.plEnd.empty() ? L"Rester sur le dernier média" : L"Transition AUTO vers " + cfg.plEnd, false);
                ui.text(L"Son du média choisi", rf(1426, 846, 1890, 876), Font::Small, colors::dim);
                if (si >= 0 && cams[size_t(si)].video && cams[size_t(si)].video->hasAudio())
                    field(kDSound, mediaCh(cams[size_t(si)]).s.follow ? L"Suit l'image (entendu à l'antenne seulement)" : L"Indépendant (toujours dans le mélange)", false);
                else field(kDSound, L"Pas de son", false);
                ui.textBlock(L"Un fichier son (musique d'attente) est indépendant : lancez-le ici, réglez son niveau dans le mélangeur.", rf(1426, 940, 1890, 1040), Font::Small, colors::dim);
                ui.end();
                ++chromeCount;
            }
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            for (int t = 0; t < int(lib.size()) && t < 8; ++t)
                if (tileFrames[size_t(lib[size_t(t)])] && medKind(cams[size_t(lib[size_t(t)])]) != 2) comp.blit(*tileFrames[size_t(lib[size_t(t)])], uiTex.Get(), medTile(t));
            if (si >= 0 && tileFrames[size_t(si)] && medKind(cams[size_t(si)]) != 2) comp.blit(*tileFrames[size_t(si)], uiTex.Get(), kDVideo);
            over.begin();
            for (int t = 0; t < int(lib.size()) && t < 8; ++t) {
                const Camera& c = cams[size_t(lib[size_t(t)])];
                const RECT r = medTile(t);
                const std::wstring d = !c.video ? L"image" : mmss(c.video->durationS());
                const float w = over.measure(d, Font::Mono) + 14;
                over.fill(rf(float(r.right) - w, float(r.top), float(r.right), float(r.top) + 26), Color{0, 0, 0, 0.75f}, 4);
                over.text(d, rf(float(r.right) - w, float(r.top), float(r.right), float(r.top) + 26), Font::Mono, colors::text, Align::Center);
                if (lib[size_t(t)] == pgm) {
                    over.fill(rf(float(r.left), float(r.top), float(r.left) + 54, float(r.top) + 26), red, 4);
                    over.text(L"PGM", rf(float(r.left), float(r.top), float(r.left) + 54, float(r.top) + 26), Font::Mono, colors::text, Align::Center);
                }
            }
            if (si >= 0 && (si == pgm || (cfg.pro && si == pvw))) {
                const bool p = si == pgm;
                over.fill(rf(float(kDVideo.left), float(kDVideo.top), float(kDVideo.left) + 70, float(kDVideo.top) + 34), p ? red : green, 4);
                over.text(p ? L"PGM" : L"PVW", rf(float(kDVideo.left), float(kDVideo.top), float(kDVideo.left) + 70, float(kDVideo.top) + 34), Font::Button, colors::text, Align::Center);
            }
            over.end();
            {
                ComPtr<ID3D11Texture2D> back;
                swap->GetBuffer(0, IID_PPV_ARGS(&back));
                gpu.ctx->CopyResource(back.Get(), uiTex.Get());
                swap->Present(1, 0);
            }
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }

        if (mixView) {   // ================================================ MÉLANGEUR AUDIO (maquette 06)
            const auto strips = mixStrips(cams);
            MixerInput* sel = mixer.find(selMix);
            if (!sel && !strips.empty()) sel = strips[0];
            {
                ui.begin();
                ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
                ui.fill(rf(0, 0, W, 76), Color{0.055f, 0.06f, 0.07f});
                ui.fill(rf(0, 75, W, 76), line);
                button(kSBack, L"← Régie", btn, colors::text);
                ui.text(L"Mélangeur audio", rf(168, 0, 410, 76), Font::Normal, colors::text);
                ui.fill(rf(416, 12, 844, 64), Color{0.04f, 0.045f, 0.055f}, 9);
                if (!cfg.afv) ui.fill(rf(kMConsole), blue, 7); else ui.fill(rf(kMAfv), blue, 7);
                ui.text(L"Console fixe", rf(kMConsole), Font::Button, cfg.afv ? colors::dim : colors::text, Align::Center);
                ui.text(L"Audio Follow Video", rf(kMAfv), Font::Button, cfg.afv ? colors::text : colors::dim, Align::Center);
                if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(856, 0, 1182, 76), Font::Small, amber);
                else ui.textBlock(cfg.afv ? L"Les caméras suivent l'image ; micro et PC restent fixes." : L"Changer de caméra ne change pas le son.", rf(856, 16, 1182, 70), Font::Small, colors::dim);
                ui.fill(rf(kMLufs), Color{0.03f, 0.035f, 0.04f}, 8);
                ui.frame(rf(kMLufs), line, 1.5f, 8);
                auto lu = [](double v) { return v <= -69 ? std::wstring(L"—") : wfmt(L"%.1f", v); };
                ui.text(L"M " + lu(mixer.loud.momentary) + L" · S " + lu(mixer.loud.shortTerm) + L" · I " + lu(mixer.loud.integrated) + L" LUFS", rf(kMLufs), Font::Mono, colors::text, Align::Center);
                ui.text(wfmt(L"48 kHz · bloc 10 ms · %d décrochage", mixer.dropouts) + (mixer.dropouts > 1 ? L"s" : L""), rf(1540, 0, 1906, 76), Font::Small, colors::dim, Align::Right);

                auto knob = [&](float cx, float y) {
                    ui.fill(rf(cx - 19, y - 9, cx + 19, y + 9), Color{0.80f, 0.82f, 0.86f}, 4);
                    ui.fill(rf(cx - 19, y - 1, cx + 19, y + 1), Color{0.35f, 0.37f, 0.42f});
                };
                auto fadText = [](float db) { return db <= -60 ? std::wstring(L"-∞") : wfmt(L"%.1f", db); };
                auto mutesolo = [&](const RECT& r, bool mute, bool solo, bool withSolo) {
                    const RECT mb{r.left + 12, r.bottom - 46, r.left + 50, r.bottom - 10}, sb{r.left + 58, r.bottom - 46, r.left + 96, r.bottom - 10};
                    button(mb, L"M", mute ? white : btn, mute ? colors::black : colors::text, Font::Button);
                    if (withSolo) button(sb, L"S", solo ? blue : btn, colors::text, Font::Button, solo ? blue : line);
                };

                // ---- entrées
                card(kMIn);
                label(L"ENTRÉES", 30, 94);
                if (strips.empty()) ui.text(L"Aucune entrée : connectez une caméra Zu (son AAC) ou un micro au PC.", rf(30, 130, 1440, 170), Font::Body, colors::dim);
                for (size_t k = 0; k < strips.size(); ++k) {
                    const MixerInput& m = *strips[k];
                    const RECT r = mixStrip(int(k));
                    const bool isSel = sel == strips[k];
                    const bool live = !m.s.mute && m.s.fader > -60 && (!cfg.afv || !m.camera || (n && m.id == narrow(cams[size_t(std::clamp(pgm, 0, n - 1))].name)));
                    ui.fill(rf(r), isSel ? Color{0.09f, 0.11f, 0.16f} : Color{0.07f, 0.075f, 0.09f}, 10);
                    ui.frame(rf(r), isSel ? blue : line, isSel ? 2.f : 1.5f, 10);
                    std::wstring name = upper(m.label);
                    if (name.size() > 10) name = name.substr(0, 9) + L"…";
                    ui.text(name, rf(float(r.left), float(r.top) + 6, float(r.right), float(r.top) + 34), Font::Button, colors::text, Align::Center);
                    ui.text(m.present() ? (m.camera ? L"AAC" : m.kind) : L"silence", rf(float(r.left), float(r.top) + 34, float(r.right), float(r.top) + 58), Font::Mono,
                            m.present() ? colors::dim : Color{0.45f, 0.30f, 0.12f}, Align::Center);
                    meterV(float(r.left) + 14, kMFadTop - 6, kMFadBot + 6, m.meterDb);
                    meterV(float(r.left) + 28, kMFadTop - 6, kMFadBot + 6, m.meterDb);
                    const float fx = float(r.left) + 74;
                    ui.fill(rf(fx - 3, kMFadTop, fx + 3, kMFadBot), Color{0.03f, 0.035f, 0.04f}, 3);
                    ui.fill(rf(fx - 8, faderY(0, kMFadTop, kMFadBot) - 1, fx + 8, faderY(0, kMFadTop, kMFadBot) + 1), line);
                    knob(fx, faderY(m.s.fader, kMFadTop, kMFadBot));
                    ui.text(fadText(m.s.fader), rf(float(r.left), kMFadBot + 14, float(r.right), kMFadBot + 42), Font::Mono, live ? colors::text : colors::dim, Align::Center);
                    if (cfg.afv && m.camera) ui.text(live ? L"● antenne" : L"suit l'image", rf(float(r.left), kMFadBot + 42, float(r.right), kMFadBot + 64), Font::Small, live ? red : colors::dim, Align::Center);
                    mutesolo(r, m.s.mute, m.s.solo, true);
                }

                // ---- bus de sortie
                card(kMBus);
                label(L"BUS DE SORTIE", 30, 736);
                auto busStrip = [&](const RECT& r, const wchar_t* t, const wchar_t* sub, const float* db, const ChannelSettings& s, const std::wstring& val, bool hi) {
                    ui.fill(rf(r), hi ? Color{0.09f, 0.11f, 0.16f} : Color{0.07f, 0.075f, 0.09f}, 10);
                    ui.frame(rf(r), hi ? Color{0.22f, 0.29f, 0.42f} : line, 1.5f, 10);
                    ui.text(t, rf(float(r.left), float(r.top) + 6, float(r.right), float(r.top) + 34), Font::Button, colors::text, Align::Center);
                    ui.text(sub, rf(float(r.left), float(r.top) + 34, float(r.right), float(r.top) + 56), Font::Mono, colors::dim, Align::Center);
                    meterV(float(r.left) + 18, kMBusTop - 6, kMBusBot + 6, db[0]);
                    meterV(float(r.left) + 32, kMBusTop - 6, kMBusBot + 6, db[1]);
                    const float fx = float(r.left) + 92;
                    ui.fill(rf(fx - 3, kMBusTop, fx + 3, kMBusBot), Color{0.03f, 0.035f, 0.04f}, 3);
                    knob(fx, faderY(s.fader, kMBusTop, kMBusBot));
                    ui.text(val, rf(float(r.left), kMBusBot + 4, float(r.right), kMBusBot + 30), Font::Mono, colors::text, Align::Center);
                    const RECT mb{r.left + 12, r.bottom - 44, r.right - 12, r.bottom - 10};
                    button(mb, s.mute ? L"COUPÉ" : L"M", s.mute ? white : btn, s.mute ? colors::black : colors::text, Font::Button);
                };
                const float pk = std::max(mixer.pgmDb[0], mixer.pgmDb[1]);
                busStrip(kMPgm, L"PROGRAM", L"PGM + REC", mixer.pgmDb, mixer.pgm, pk <= -60 ? std::wstring(L"-∞ dBTP") : wfmt(L"%.1f dBTP", pk), true);
                bool anySolo = false;
                for (auto& m : mixer.inputs) anySolo |= m->s.solo;
                busStrip(kMCasque, L"CASQUE", anySolo ? L"PFL (solo)" : L"mélange", mixer.casqueDb, mixer.casque, fadText(mixer.casque.fader), false);
                ui.fill(rf(kMIso), Color{0.07f, 0.075f, 0.09f}, 10);
                ui.frame(rf(kMIso), line, 1.5f, 10);
                ui.text(L"ISO", rf(float(kMIso.left), float(kMIso.top) + 6, float(kMIso.right), float(kMIso.top) + 34), Font::Button, colors::text, Align::Center);
                ui.text(L"pistes", rf(float(kMIso.left), float(kMIso.top) + 34, float(kMIso.right), float(kMIso.top) + 56), Font::Mono, colors::dim, Align::Center);
                ui.textBlock(L"Chaque fichier ISO garde le son d'origine de sa caméra, sans mixage. Réglage : écran Sorties.",
                             rf(float(kMIso.left) + 12, float(kMIso.top) + 70, float(kMIso.right) - 10, float(kMIso.bottom) - 10), Font::Small, colors::dim);
                if (mixer.limiterDb < -0.5f) ui.text(wfmt(L"limiteur %.1f dB", mixer.limiterDb), rf(30, 1058, 330, 1068), Font::Small, amber);

                ui.fill(rf(kMIntercom), Color{0.05f, 0.09f, 0.06f}, 10);
                ui.frame(rf(kMIntercom), Color{0.15f, 0.40f, 0.22f}, 1.5f, 10);
                label(L"INTERCOM — BUS ISOLÉ", float(kMIntercom.left) + 18, float(kMIntercom.top) - 26);
                ui.text(L"🔒  Jamais routable vers PROGRAM", rf(float(kMIntercom.left) + 18, float(kMIntercom.top) + 10, float(kMIntercom.right), float(kMIntercom.top) + 48), Font::Button, colors::text);
                ui.textBlock(L"Micro de la régie (F9 ou « Parler à TOUS » maintenu) → écrans distants ; « Maintenir pour parler » des écrans distants → casque de la régie. "
                             L"Rien de ce bus n'entre dans PROGRAM, l'enregistrement ou le direct. " + widen(intercom.micStatus()) + L" · " +
                             std::to_wstring(remote.listeners()) + L" écran(s) à l'écoute. Cadreurs Zu Camera : prochaine version de l'app.",
                             rf(float(kMIntercom.left) + 18, float(kMIntercom.top) + 50, float(kMIntercom.right) - 18, float(kMIntercom.bottom) - 6), Font::Body, colors::dim);
                ui.fill(rf(kMPcInfo), Color{0.07f, 0.075f, 0.09f}, 10);
                ui.frame(rf(kMPcInfo), line, 1.5f, 10);
                ui.text(L"Casque : " + (mixer.casqueName.empty() ? std::wstring(L"aucune sortie") : mixer.casqueName), rf(float(kMPcInfo.left) + 18, float(kMPcInfo.top) + 10, float(kMPcInfo.right), float(kMPcInfo.top) + 40), Font::Body, colors::text);
                ui.text(L"Micro PC : " + (mixer.micName.empty() ? std::wstring(L"aucun") : mixer.micName), rf(float(kMPcInfo.left) + 18, float(kMPcInfo.top) + 42, float(kMPcInfo.right), float(kMPcInfo.top) + 72), Font::Body, colors::text);
                ui.text(mixer.pcName.empty() ? L"Son du PC : indisponible (Windows 10 2004 ou plus récent requis)" : L"PC SON : tout le son de Windows sauf Zu (pas d'écho du casque)",
                        rf(float(kMPcInfo.left) + 18, float(kMPcInfo.top) + 74, float(kMPcInfo.right), float(kMPcInfo.top) + 104), Font::Body, colors::dim);
                ui.text(L"Double-clic : remet un fader à 0 dB · glisser pour régler · M coupe · S écoute seule au casque (PFL)",
                        rf(float(kMPcInfo.left) + 18, float(kMPcInfo.top) + 104, float(kMPcInfo.right), float(kMPcInfo.bottom) - 4), Font::Small, colors::dim);

                // ---- détail de la voie
                card(kMDet);
                label(L"DÉTAIL CANAL", 1490, 96);
                if (sel) {
                    ui.text(sel->label + (sel->camera ? L"" : L" — " + (sel->id == "MICRO" ? mixer.micName : sel->kind)), rf(1490, 114, 1890, 156), Font::Large, colors::text);
                    if (sel->rate) ui.text(wfmt(L"%d Hz · %d canal", sel->rate, sel->channels) + (sel->channels > 1 ? L"aux" : L""), rf(1700, 90, 1890, 114), Font::Mono, colors::dim, Align::Right);
                    const wchar_t* names[3] = {L"Gain", L"Décalage A/V", L"Panoramique"};
                    const float tv[3] = {(sel->s.gain + 20) / 40, float(sel->s.delayMs) / 500, (sel->s.pan + 1) / 2};
                    const std::wstring vals[3] = {wfmt(L"%+.1f dB", sel->s.gain), std::to_wstring(sel->s.delayMs) + L" ms",
                                                  std::fabs(sel->s.pan) < 0.01f ? std::wstring(L"C") : wfmt(sel->s.pan < 0 ? L"G %.0f" : L"D %.0f", std::fabs(sel->s.pan) * 100)};
                    for (int k = 0; k < 3; ++k) {
                        const RECT r = mixSlider(k);
                        const float cy = float(r.top + r.bottom) / 2;
                        ui.text(names[k], rf(float(r.left), float(r.top), kMSlX0 - 10, float(r.bottom)), Font::Body, colors::text);
                        ui.fill(rf(kMSlX0, cy - 3, kMSlX1, cy + 3), Color{0.03f, 0.035f, 0.04f}, 3);
                        const float kx = kMSlX0 + tv[k] * (kMSlX1 - kMSlX0);
                        ui.fill(rf(kx - 10, cy - 10, kx + 10, cy + 10), Color{0.85f, 0.87f, 0.9f}, 10);
                        ui.text(vals[k], rf(kMSlX1 + 6, float(r.top), float(r.right), float(r.bottom)), Font::Mono, colors::text, Align::Right);
                    }
                    auto check = [&](const RECT& r, const wchar_t* t, bool on) {
                        const RECT b{r.left, r.top + 4, r.left + 24, r.top + 28};
                        ui.fill(rf(b), on ? blue : ui_colors::field, 5);
                        ui.frame(rf(b), on ? blue : line, 1.5f, 5);
                        if (on) ui.text(L"✓", rf(b), Font::Small, colors::text, Align::Center);
                        ui.text(t, rf(float(r.left) + 34, float(r.top), float(r.right), float(r.bottom)), Font::Body, colors::text);
                    };
                    check(kMHpf, L"Passe-haut 80 Hz", sel->s.hpf);
                    check(kMGate, L"Noise gate", sel->s.gate);
                    label(L"ÉGALISEUR 4 BANDES", 1490, 348);
                    ui.fill(rf(kMEq), Color{0.03f, 0.035f, 0.04f}, 8);
                    ui.frame(rf(kMEq), line, 1.f, 8);
                    for (double f : {200.0, 1000.0, 5000.0}) ui.fill(rf(eqX(f), float(kMEq.top), eqX(f) + 1, float(kMEq.bottom)), Color{0.12f, 0.13f, 0.15f});
                    ui.fill(rf(float(kMEq.left), eqY(0), float(kMEq.right), eqY(0) + 1), Color{0.12f, 0.13f, 0.15f});
                    const Biquad bq[4] = {Biquad::lowShelf(kEqFreq[0], sel->s.eq[0]), Biquad::peak(kEqFreq[1], 1, sel->s.eq[1]), Biquad::peak(kEqFreq[2], 1, sel->s.eq[2]),
                                          Biquad::highShelf(kEqFreq[3], sel->s.eq[3])};
                    const Biquad hp = Biquad::highPass(80, 0.707);
                    float px = 0, py = 0;
                    for (int s = 0; s <= 80; ++s) {
                        const double f = 20 * std::pow(1000.0, s / 80.0);
                        double db = 0;
                        for (auto& b : bq) db += b.magDb(f);
                        if (sel->s.hpf) db += hp.magDb(f);
                        const float x = eqX(f), y = std::clamp(eqY(db), float(kMEq.top) + 2, float(kMEq.bottom) - 2);
                        if (s) ui.line(rf(px, py, x, y), blue, 2.5f);
                        px = x;
                        py = y;
                    }
                    for (int b = 0; b < 4; ++b) ui.fill(rf(eqX(kEqFreq[b]) - 7, eqY(sel->s.eq[b]) - 7, eqX(kEqFreq[b]) + 7, eqY(sel->s.eq[b]) + 7), colors::text, 7);
                    int lx = 0;
                    for (const wchar_t* t : {L"20", L"200", L"1k", L"5k", L"20k"}) {
                        const double f[5] = {20, 200, 1000, 5000, 20000};
                        const float x = std::clamp(eqX(f[lx]) + 4, float(kMEq.left) + 4, float(kMEq.right) - 40);
                        ui.text(t, rf(x, float(kMEq.bottom) - 24, x + 40, float(kMEq.bottom) - 2), Font::Mono, colors::dim);
                        ++lx;
                    }
                    ui.text(wfmt(L"%+.1f", sel->s.eq[0]) + L" · " + wfmt(L"%+.1f", sel->s.eq[1]) + L" · " + wfmt(L"%+.1f", sel->s.eq[2]) + L" · " + wfmt(L"%+.1f dB", sel->s.eq[3]),
                            rf(1490, 560, 1890, 584), Font::Mono, colors::dim, Align::Right);
                    label(L"COMPRESSEUR", 1490, 584, 200);
                    const std::wstring cv[4] = {sel->s.compThr >= 0 ? std::wstring(L"coupé") : wfmt(L"%.0f dB", sel->s.compThr), wfmt(L"%.0f:1", sel->s.compRatio),
                                                wfmt(L"%.0f ms", sel->s.compAtk), wfmt(L"%.0f ms", sel->s.compRel)};
                    for (int k = 0; k < 4; ++k) field(mixComp(k), cv[k], false, Font::Mono);
                    ui.text(L"Réduction", rf(1490, 660, 1600, 690), Font::Body, colors::text);
                    ui.fill(rf(1610, 670, 1820, 680), Color{0.03f, 0.035f, 0.04f}, 5);
                    if (sel->grDb > 0.1f) ui.fill(rf(1820 - std::min(210.f, sel->grDb * 10), 670, 1820, 680), amber, 5);
                    ui.text(wfmt(L"-%.1f", sel->grDb), rf(1826, 660, 1890, 690), Font::Mono, colors::text, Align::Right);
                    label(L"ROUTAGE", 1490, 708);
                    check(kMRoutePgm, L"PROGRAM", sel->s.toPgm);
                    check(kMRouteCasque, L"Casque", sel->s.toCasque);
                    ui.text(sel->camera ? L"ISO : son d'origine de la caméra, toujours enregistré" : L"ISO : réservé aux caméras", rf(1490, 772, 1890, 800), Font::Small, colors::dim);
                    ui.text(L"Intercom : interdit", rf(1490, 804, 1890, 832), Font::Small, colors::dim);
                    ui.text(L"Entrée : " + dbText(sel->inDb) + L" dBFS · sortie : " + dbText(sel->meterDb) + L" dBFS", rf(1490, 850, 1890, 880), Font::Mono, colors::dim);
                    if (sel->id == "PC") ui.textBlock(L"Le son du PC n'est pas envoyé au casque par défaut : sinon on s'entendrait en double.", rf(1490, 890, 1890, 960), Font::Small, colors::dim);
                    button(kMReset, L"Remettre la voie à zéro", btn, colors::text);
                } else {
                    ui.text(L"Choisissez une voie.", rf(1490, 120, 1890, 160), Font::Body, colors::dim);
                }
                ui.end();
                ++chromeCount;
            }
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            {
                ComPtr<ID3D11Texture2D> back;
                swap->GetBuffer(0, IID_PPV_ARGS(&back));
                gpu.ctx->CopyResource(back.Get(), uiTex.Get());
                swap->Present(1, 0);
            }
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }

        if (outView) {   // ================================================ SORTIES : DIFFUSION & ENREGISTREMENT (maquette 08)
            ensureDests();
            if (gFrameNo % 90 == 1 || history.empty()) scanHistory();
            if (chromeDirty || gFrameNo % 10 == 0 || focus) {
                chromeDirty = false;
                ui.begin();
                ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
                ui.fill(rf(0, 0, W, 76), Color{0.055f, 0.06f, 0.07f});
                ui.fill(rf(0, 75, W, 76), line);
                button(kSBack, L"← Régie", btn, colors::text);
                ui.text(L"Sorties", rf(168, 0, 400, 76), Font::Normal, colors::text);
                if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(420, 0, 1120, 76), Font::Small, amber, Align::Center);
                ui.text(L"Une seule compression partagée · la panne d'une destination n'arrête ni les autres ni l'enregistrement", rf(1000, 0, 1900, 76), Font::Small, colors::dim, Align::Right);

                // ---- diffusion en direct
                card(kOLeft);
                label(L"DIFFUSION EN DIRECT", 30, 96);
                int enabled = 0, onAir = 0;
                for (size_t i = 0; i < cfg.dests.size(); ++i) {
                    enabled += cfg.dests[i].on ? 1 : 0;
                    onAir += live[i] && liveSt[i].state == LiveStatus::Live ? 1 : 0;
                }
                ui.text(liveCount() ? std::to_wstring(onAir) + L" destination" + (onAir > 1 ? L"s" : L"") + L" sur " + std::to_wstring(liveCount()) + L" en direct"
                                    : L"Hors direct · " + std::to_wstring(enabled) + L" destination" + (enabled > 1 ? L"s" : L"") + L" cochée" + (enabled > 1 ? L"s" : L""),
                        rf(30, 116, 840, 158), Font::Large, colors::text);
                ui.fill(rf(844, 102, 1024, 148), Color{0.04f, 0.045f, 0.055f}, 9);
                ui.fill(rf(kODirect), blue, 7);
                ui.text(L"Direct", rf(kODirect), Font::Button, colors::text, Align::Center);
                ui.text(L"Relais", rf(kORelay), Font::Button, colors::dim, Align::Center);
                ui.fill(rf(kOProfile), Color{0.045f, 0.05f, 0.06f}, 10);
                ui.frame(rf(kOProfile), line, 1.5f, 10);
                label(L"PROFIL PARTAGÉ", 46, 174, 180);
                std::wstring encN = widen(rec.encName.empty() ? narrow(hw.encoder) : rec.encName);
                for (const wchar_t* cut : {L" H264 Encoder MFT", L" H.264 Encoder MFT", L" Encoder MFT", L"®", L"(R)", L" Video", L"Intel "})
                    if (auto p = encN.find(cut); p != std::wstring::npos) encN.erase(p, wcslen(cut));
                ui.text(wfmt(L"1080p30 · H.264 %ls · %d Mb/s CBR · GOP 1 s · AAC", encN.c_str(), opt.bitrate / 1000000), rf(214, 166, 1010, 204), Font::Mono, colors::text);
                const int dn = std::max(1, liveCount() ? liveCount() : enabled);
                ui.text(wfmt(L"Montant requis ≈ %.1f Mb/s pour %d destination%ls (+25 %% de marge) · l'enregistrement n'en consomme pas",
                             double(opt.bitrate) / 1e6 * dn * 1.25 + 0.2, dn, dn > 1 ? L"s" : L""),
                        rf(46, 206, 1010, 240), Font::Body, green);
                for (size_t i = 0; i < cfg.dests.size() && i < 3; ++i) {
                    const int k = int(i);
                    const Dest& d = cfg.dests[i];
                    const RECT r = destCard(k);
                    const LiveStatus& s = liveSt[i];
                    const bool srt = d.url.rfind("srt://", 0) == 0;
                    const bool waiting = live[i] && (s.state == LiveStatus::Waiting || s.state == LiveStatus::Error);
                    const bool onair = live[i] && s.state == LiveStatus::Live;
                    ui.fill(rf(r), Color{0.075f, 0.08f, 0.095f}, 12);
                    ui.frame(rf(r), onair ? Color{0.45f, 0.13f, 0.13f} : waiting ? Color{0.55f, 0.38f, 0.08f} : line, 2, 12);
                    const RECT cb = destCheck(k);
                    ui.fill(rf(cb), d.on ? blue : ui_colors::field, 6);
                    ui.frame(rf(cb), d.on ? blue : line, 1.5f, 6);
                    if (d.on) ui.text(L"✓", rf(cb), Font::Button, colors::text, Align::Center);
                    const float nx = float(r.left) + 64;
                    ui.text(d.name, rf(nx, float(r.top) + 12, nx + 320, float(r.top) + 58), Font::Large, colors::text);
                    float bx = nx + ui.measure(d.name, Font::Large) + 14;
                    if (srt) { ui.text(L"SRT", rf(bx, float(r.top) + 12, bx + 50, float(r.top) + 58), Font::Mono, colors::dim); bx += 54; }
                    std::wstring badgeTxt;
                    Color bc = btn, bt = colors::text;
                    if (onair) { badgeTxt = L"EN DIRECT " + hms(int64_t(s.liveSeconds)); bc = red; }
                    else if (waiting) { badgeTxt = wfmt(L"RECONNEXION %d · dans %d s", s.retries, s.retryInS); bc = amber; bt = Color{0.12f, 0.08f, 0.02f}; }
                    else if (live[i]) { badgeTxt = L"CONNEXION…"; bc = blue; }
                    else if (!d.on) { badgeTxt = L"DÉCOCHÉE"; bt = colors::dim; }
                    else if (!srt && d.key.empty()) { badgeTxt = L"CLÉ MANQUANTE"; bt = amber; }
                    else { badgeTxt = L"PRÊTE"; bt = colors::dim; }
                    const float bw = ui.measure(badgeTxt, Font::Button) + 24;
                    ui.fill(rf(bx, float(r.top) + 18, bx + bw, float(r.top) + 52), bc, 6);
                    ui.text(badgeTxt, rf(bx, float(r.top) + 18, bx + bw, float(r.top) + 52), Font::Button, bt, Align::Center);
                    button(destMain(k), live[i] ? L"Arrêter" : L"Démarrer", btn, colors::text);
                    if (waiting) button(destForce(k), L"Forcer", btn, colors::text);
                    ui.text(srt ? L"Adresse SRT (srt://hôte:port?latency=500)" : L"Serveur", rf(float(r.left) + 18, float(r.top) + 62, float(r.left) + 560, float(r.top) + 90), Font::Small, colors::dim);
                    ui.text(srt ? L"Streamid (facultatif)" : L"Clé de diffusion", rf(float(r.left) + 574, float(r.top) + 62, float(r.right) - 146, float(r.top) + 90), Font::Small, colors::dim);
                    field(destUrl(k), widen(d.url), focus == 70 + 2 * k, Font::Mono);
                    const std::wstring keyShown = srt ? widen(d.key) : std::wstring(std::min<size_t>(d.key.size(), 18), L'•');
                    field(destKey(k), keyShown, focus == 71 + 2 * k, Font::Mono);
                    if (d.key.empty() && focus != 71 + 2 * k)
                        ui.text(srt ? L"aucun" : L"collez la clé (Ctrl+V)", rf(float(destKey(k).left) + 14, float(destKey(k).top), float(destKey(k).right), float(destKey(k).bottom)), Font::Body, colors::dim);
                    button(destReplace(k), L"Remplacer", btn, colors::text);
                    const float sy = float(r.top) + 144;
                    if (waiting && !s.message.empty()) {
                        ui.text(widen(s.message) + L". Les autres destinations et l'enregistrement continuent.", rf(float(r.left) + 18, sy, float(r.right) - 18, sy + 28), Font::Small, amber);
                        ui.text(wfmt(L"0,00 Mb/s   coupée depuis %ls", hms(int64_t(s.downSeconds)).c_str()), rf(float(r.left) + 18, sy + 28, float(r.left) + 520, sy + 54), Font::Mono, colors::dim);
                    } else if (live[i]) {
                        std::wstring line1 = wfmt(L"%.2f Mb/s   ", s.mbps);
                        if (srt) line1 += s.rttMs >= 0 ? wfmt(L"RTT %.0f ms · ", s.rttMs) + wfmt(L"%.1f %% retransmis", std::max(0.0, s.retransPct)) : L"";
                        else line1 += std::to_wstring(s.dropped) + (s.dropped > 1 ? L" images perdues" : L" image perdue") + wfmt(L" · file %.0f ms", s.queueMs);
                        ui.text(line1, rf(float(r.left) + 18, sy + 6, float(r.left) + 520, sy + 50), Font::Mono, colors::text);
                    } else {
                        ui.text(d.url.rfind("rtmps://", 0) == 0 ? L"RTMPS : liaison chiffrée (TLS)" : srt ? L"SRT en appel : serveur privé, autre régie Zu, relais"
                                                                                                         : L"RTMP : collez l'adresse et la clé de votre plateforme",
                                rf(float(r.left) + 18, sy + 6, float(r.left) + 520, sy + 50), Font::Small, colors::dim);
                    }
                    // histogramme du débit (12 s)
                    const float hx0 = float(r.left) + 530, hx1 = float(r.right) - 18, hy0 = sy + 8, hy1 = sy + 50;
                    const auto& hist = liveHist[i];
                    const float bwid = (hx1 - hx0) / 12.f;
                    const float ref = float(opt.bitrate) / 1e6f * 1.3f;
                    for (int b = 0; b < 12; ++b) {
                        const size_t idx = hist.size() >= 12 ? hist.size() - 12 + size_t(b) : size_t(b);
                        const float v = idx < hist.size() ? std::clamp(hist[idx] / ref, 0.f, 1.f) : 0.f;
                        const float x0 = hx0 + float(b) * bwid + 2;
                        if (v > 0.02f) ui.fill(rf(x0, hy1 - (hy1 - hy0) * v, x0 + bwid - 4, hy1), Color{0.22f, 0.29f, 0.42f}, 2);
                        else ui.fill(rf(x0, hy1 - 3, x0 + bwid - 4, hy1), live[i] ? Color{0.45f, 0.32f, 0.08f} : line, 1);
                    }
                }
                if (liveCount()) {
                    ui.fill(rf(kOAll), Color{0.09f, 0.05f, 0.055f}, 12);
                    ui.frame(rf(kOAll), red, 2.5f, 12);
                    ui.text(L"ARRÊTER TOUT LE DIRECT  ·  " + hms(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - liveStarted).count()),
                            rf(kOAll), Font::Large, colors::text, Align::Center);
                } else {
                    ui.fill(rf(kOAll), blue, 12);
                    ui.text(enabled ? L"DÉMARRER LE DIRECT (" + std::to_wstring(enabled) + (enabled > 1 ? L" destinations)" : L" destination)") : L"COCHEZ UNE DESTINATION",
                            rf(kOAll), Font::Large, colors::text, Align::Center);
                }

                // ---- enregistrement local
                card(kORec);
                label(L"ENREGISTREMENT LOCAL", 1070, 96);
                {
                    wchar_t lp[MAX_PATH];
                    std::wstring od = GetLongPathNameW(widen(opt.outDir).c_str(), lp, MAX_PATH) ? lp : widen(opt.outDir);
                    if (od.size() > 34) od = L"…" + od.substr(od.size() - 33);
                    ui.text(od + L"\\", rf(1070, 116, 1670, 160), Font::Large, colors::text);
                }
                const auto secsRec = rec.active() ? std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - rec.started).count() : 0;
                if (rec.active()) pill(float(kORecBtn.left), float(kORecBtn.top), float(kORecBtn.right - kORecBtn.left), float(kORecBtn.bottom - kORecBtn.top), L"● REC " + hms(secsRec), redDeep, red, red);
                else pill(float(kORecBtn.left), float(kORecBtn.top), float(kORecBtn.right - kORecBtn.left), float(kORecBtn.bottom - kORecBtn.top), L"● ENREGISTRER", btn, colors::text, line);
                uint64_t pgmSize = 0, isoSize = 0;
                int isoCams = 0;
                for (auto& it : history) if (rec.active() && it.path == widen(rec.path)) pgmSize = it.size;
                for (auto& c : cams) if (!c.media && c.main) { ++isoCams; isoSize += c.main->isoBytes(); }
                struct RC { const wchar_t* t; std::wstring d, st; Color c; };
                const RC rcs[3] = {
                    {L"PROGRAM", wfmt(L"MPEG-TS · %d Mb/s · lisible même s'il est interrompu", opt.bitrate / 1000000),
                     rec.active() ? wfmt(L"ACTIF · %.1f Go", double(pgmSize) / 1e9) : L"PRÊT", rec.active() ? red : colors::dim},
                    {L"ISO", L"Flux de chaque caméra copié sans réencodage · TS",
                     !cfg.iso ? L"DÉSACTIVÉ (cliquer)" : isoCams == 0 ? L"AUCUNE CAMÉRA" : rec.active() ? wfmt(L"ACTIF · %.1f Go", double(isoSize) / 1e9) : L"ACTIVÉ", cfg.iso && rec.active() ? red : colors::dim},
                    {L"CLEAN FEED", L"Sans logo ni titres", L"À VENIR", colors::dim}};
                for (int k = 0; k < 3; ++k) {
                    const RECT r = recCard(k);
                    ui.fill(rf(r), Color{0.075f, 0.08f, 0.095f}, 10);
                    ui.frame(rf(r), (k == 0 && rec.active()) || (k == 1 && cfg.iso && rec.active()) ? Color{0.45f, 0.13f, 0.13f} : line, 1.5f, 10);
                    ui.text(k == 1 ? std::wstring(L"ISO × ") + std::to_wstring(isoCams) : rcs[k].t, rf(float(r.left) + 16, float(r.top) + 8, float(r.right) - 10, float(r.top) + 40), Font::Normal, colors::text);
                    ui.textBlock(rcs[k].d, rf(float(r.left) + 16, float(r.top) + 42, float(r.right) - 10, float(r.top) + 90), Font::Small, colors::dim);
                    ui.text(rcs[k].st, rf(float(r.left) + 16, float(r.top) + 90, float(r.right) - 10, float(r.bottom) - 4), Font::Mono, rcs[k].c);
                }
                ui.text(L"Disque " + widen(opt.outDir).substr(0, 2), rf(1070, 312, 1180, 340), Font::Body, colors::dim);
                ui.fill(rf(1180, 320, 1640, 332), Color{0.03f, 0.035f, 0.04f}, 6);
                if (diskTotal) ui.fill(rf(1180, 320, 1180 + 460 * float(diskTotal - diskFree) / float(diskTotal), 332), blue, 6);
                const double hoursLeft = double(diskFree) * 8 / (double(opt.bitrate) * (1 + (cfg.iso ? std::max(1, isoCams) : 0)) + 1) / 3600;
                ui.text(wfmt(L"%.0f Go libres ≈ %.0f h", double(diskFree) / 1e9, hoursLeft), rf(1650, 310, 1890, 342), Font::Mono, colors::text, Align::Right);
                ui.textBlock(L"Nom automatique : {projet}_{AAAAMMJJ-HHMMSS}_{PGM|ISO-CAMx}.ts. Un fichier interrompu (coupure, plantage) reste lisible jusqu'à la dernière seconde écrite.",
                             rf(1070, 352, 1890, 420), Font::Small, colors::dim);

                // ---- historique
                card(kOHist);
                label(L"HISTORIQUE DES ENREGISTREMENTS", 1070, 462);
                button(kOOpen, L"Ouvrir le dossier", btn, colors::text);
                if (history.empty()) ui.text(L"Aucun enregistrement dans ce dossier.", rf(1070, 510, 1890, 550), Font::Body, colors::dim);
                for (size_t r = 0; r < history.size() && r < 6; ++r) {
                    const auto& it = history[r];
                    const RECT rr = histRow(int(r));
                    ui.fill(rf(float(rr.left), float(rr.bottom), float(rr.right), float(rr.bottom) + 1), line);
                    ui.text(it.name, rf(float(rr.left) + 4, float(rr.top), 1560, float(rr.bottom)), Font::Mono, colors::text);
                    const bool current = rec.active() && it.path == widen(rec.path);
                    const bool recovered = !recoveredRec.empty() && it.path == recoveredRec;
                    const bool iso = it.name.find(L"_ISO-") != std::wstring::npos;
                    const double secs = double(it.size) * 8 / (iso ? 8e6 : double(opt.bitrate) + 160000);
                    ui.text(L"≈ " + hms(int64_t(secs)), rf(1566, float(rr.top), 1680, float(rr.bottom)), Font::Small, colors::text);
                    ui.text(wfmt(L"%.1f Go", double(it.size) / 1e9), rf(1680, float(rr.top), 1760, float(rr.bottom)), Font::Small, colors::text);
                    ui.text(current ? L"En cours" : recovered ? L"Récupéré" : L"Complet", rf(1764, float(rr.top), 1890, float(rr.bottom)), Font::Small,
                            current ? red : recovered ? amber : green, Align::Right);
                }

                // ---- moniteurs et 2e écran
                card(kOMon);
                label(L"MONITEURS & 2E ÉCRAN", 1070, 800);
                const int mons = GetSystemMetrics(SM_CMONITORS);
                ui.text(mons > 1 ? L"Sortie plein écran PROGRAM → Écran 2" : L"Sortie plein écran PROGRAM → aucun 2e écran détecté", rf(1070, 820, 1690, 864), Font::Body, colors::text);
                button(kOScreen, L"Changer", btn, colors::text);
                ui.text(L"Flux moniteur (PGM 720p, 3 Mb/s) · arrive avec le mode MONITOR", rf(1070, 904, 1690, 948), Font::Body, colors::dim);
                button(kOMonitor, L"Gérer", btn, colors::text);
                ui.textBlock(L"Astuce : pour un écran dans la salle, un 2e écran HDMI sur ce PC suffit ; pour un écran éloigné, une autre régie Zu peut recevoir le PROGRAM en SRT (Serveur privé).",
                             rf(1070, 970, 1890, 1050), Font::Small, colors::dim);
                ui.end();
                ++chromeCount;
            }
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            {
                ComPtr<ID3D11Texture2D> back;
                swap->GetBuffer(0, IID_PPV_ARGS(&back));
                gpu.ctx->CopyResource(back.Get(), uiTex.Get());
                swap->Present(1, 0);
            }
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }

        if (srcView) {   // ================================================ SOURCES & APPAIRAGE (maquette 07)
            const std::wstring qrText = L"ZU:" + widen(ip) + L":7401:7403:" + pairCode;
            if (qrText != qrFor) { qrFor = qrText; qr = qrEncode(narrow(qrText)); chromeDirty = true; }
            auto camStat = [&](int i) { return cams[size_t(i)].main ? cams[size_t(i)].main->status() : std::string(); };
            auto camLabel = [&](int i) -> std::wstring {
                std::lock_guard<std::mutex> lk(pairing.mu);
                const Device* d = pairing.find(cams[size_t(i)].key);
                return cams[size_t(i)].name + (d && !d->label.empty() ? L" · " + upper(d->label) : L"");
            };
            auto stateOf = [&](int i, Color& col) -> std::wstring {
                const auto& c = cams[size_t(i)];
                const std::string st = camStat(i);
                const int bat = st.empty() || statField(st, "bat").empty() ? 100 : std::atoi(statField(st, "bat").c_str());
                if (!c.main || !c.main->isConnected()) { col = colors::dim; return L"Reconnexion…"; }
                if (i == pgm) { col = red; return L"PGM"; }
                if (cfg.pro && i == pvw) { col = green; return L"PVW"; }
                if (c.rttMs > 60 || bat < 15) { col = amber; return L"ALERTE"; }
                col = colors::dim;
                return L"Disponible";
            };
            if (chromeDirty || gFrameNo % 10 == 0 || focus) {
                chromeDirty = false;
                ui.begin();
                ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});
                // barre du haut
                ui.fill(rf(0, 0, W, 76), Color{0.055f, 0.06f, 0.07f});
                ui.fill(rf(0, 75, W, 76), line);
                button(kSBack, L"← Régie", btn, colors::text);
                ui.text(L"Sources", rf(168, 0, 400, 76), Font::Normal, colors::text);
                if (std::chrono::steady_clock::now() < statusUntil) ui.text(status, rf(420, 0, 1180, 76), Font::Small, amber, Align::Center);
                ui.text(L"Projet « " + cfg.project + L" » · " + widen(ip) + L" · découverte UDP 7400 · SRT 7401 / 7403", rf(1100, 0, 1900, 76), Font::Body, colors::dim, Align::Right);

                // ajouter une source
                card(kSLeft);
                label(L"AJOUTER UNE SOURCE", 36, 98);
                for (int k = 0; k < 15; ++k) {
                    const RECT r = addRow(k);
                    if (k == 0) {
                        ui.fill(rf(r), blueDeep, 9);
                        ui.frame(rf(r), blue, 2, 9);
                    }
                    const bool ok = addKindReady(k);
                    ui.text(kAddKinds[k], rf(float(r.left) + 14, float(r.top), float(r.right) - 70, float(r.bottom)), Font::Body, ok ? colors::text : colors::dim);
                    if (k == 0) ui.text(std::to_wstring(srcRows.size()), rf(float(r.right) - 60, float(r.top), float(r.right) - 14, float(r.bottom)), Font::Normal, colors::text, Align::Right);
                    else if (!ok) ui.text(k == 13 ? L"phase 7" : k == 14 ? L"futur" : L"à venir", rf(float(r.right) - 90, float(r.top), float(r.right) - 12, float(r.bottom)), Font::Small, colors::dim, Align::Right);
                }

                // QR et code
                card(kSQr);
                {
                    const float m = 5, q = 2;   // taille d'un module, zone calme (modules)
                    const float x0 = 362, y0 = 160, side = (float(qr.size) + 2 * q) * m;
                    ui.fill(rf(x0, y0, x0 + side, y0 + side), Color{1, 1, 1, 1}, 8);
                    for (int yy = 0; yy < qr.size; ++yy)
                        for (int xx = 0; xx < qr.size; ++xx)
                            if (qr.at(xx, yy)) ui.fill(rf(x0 + (q + float(xx)) * m, y0 + (q + float(yy)) * m, x0 + (q + float(xx) + 1) * m, y0 + (q + float(yy) + 1) * m), Color{0, 0, 0, 1});
                    label(L"CONNECTER UNE CAMÉRA", 572, 150);
                    ui.textBlock(L"Dans Zu Camera : scanner ce QR, ou choisir la régie dans la liste, ou saisir le code.", rf(572, 174, 900, 262), Font::Body, colors::text);
                    ui.text(pairCode.substr(0, 3) + L" " + pairCode.substr(3), rf(572, 258, 900, 336), Font::Huge, colors::text);
                    uint32_t h = 2166136261u;
                    for (char ch : narrow(hw.host) + ip) h = (h ^ uint8_t(ch)) * 16777619u;
                    ui.textBlock(wfmt(L"Empreinte régie %02X:%02X:%02X:%02X", h >> 24, (h >> 16) & 255, (h >> 8) & 255, h & 255) +
                                     L" · code à usage unique, renouvelé toutes les 5 min",
                                 rf(572, 340, 900, 404), Font::Small, colors::dim);
                }

                // demande de connexion
                if (!pend.key.empty()) {
                    ui.fill(rf(kSReq), ui_colors::card, 12);
                    ui.frame(rf(kSReq), blue, 2, 12);
                    ui.dot(952, 113, 6, blue);
                    label(L"DEMANDE DE CONNEXION" + (pend.count > 1 ? L" · " + std::to_wstring(pend.count) + L" EN ATTENTE" : std::wstring()), 966, 100, 520, blue);
                    ui.text(pend.model.empty() ? pend.cam : pend.model, rf(944, 128, 1480, 170), Font::Large, colors::text);
                    std::wstring wifi = L"—";
                    if (!pend.stat.empty()) {
                        const int f = std::atoi(statField(pend.stat, "f").c_str());
                        wifi = (f > 4900 ? L"5 GHz" : f > 0 ? L"2,4 GHz" : L"?") + std::wstring(L" · ") + widen(statField(pend.stat, "rssi")) + L" dBm · " +
                               widen(statField(pend.stat, "lk")) + L" Mb/s";
                    }
                    const std::pair<const wchar_t*, std::wstring> rows[4] = {
                        {L"Adresse", widen(pend.ip)}, {L"Clé appareil", prettyKey(pend.key)},
                        {L"Capacités", pend.caps.empty() ? L"—" : widen(pend.caps)}, {L"Wi-Fi", wifi}};
                    for (int k = 0; k < 4; ++k) {
                        const float y = 172.f + float(k) * 24;
                        ui.text(rows[k].first, rf(944, y, 1080, y + 24), Font::Small, colors::dim);
                        ui.text(rows[k].second, rf(1080, y, 1480, y + 24), k < 2 ? Font::Mono : Font::Small, colors::text);
                    }
                    ui.text(L"Nom dans la production", rf(944, 270, 1480, 298), Font::Small, colors::dim);
                    field(kSReqName, pendLabel.empty() && focus != 50 ? std::wstring() : pend.cam + L" · " + pendLabel, focus == 50);
                    if (pendLabel.empty() && focus != 50)
                        ui.text(pend.cam + L" · nom du poste (ex. BALCON)", rf(float(kSReqName.left) + 14, float(kSReqName.top), float(kSReqName.right), float(kSReqName.bottom)), Font::Body, colors::dim);
                    button(kSRefuse, L"Refuser", btn, colors::text);
                    button(kSAccept, L"Accepter comme Cadreur", blue, colors::text, Font::Button, blue);
                } else {
                    card(kSReq);
                    label(L"DEMANDE DE CONNEXION", 944, 100);
                    ui.text(L"Aucune demande en attente", rf(944, 128, 1480, 170), Font::Large, colors::dim);
                    ui.textBlock(L"Une caméra qui se connecte avec le bon code (ou le QR) est acceptée d'office. Sans code, sa demande apparaît ici : "
                                 L"vous l'acceptez ou la refusez. Une caméra acceptée se reconnecte ensuite toute seule.",
                                 rf(944, 180, 1480, 300), Font::Body, colors::dim);
                }

                // tableau des caméras
                card(kSTable);
                const float cx[7] = {364, 560, 718, 970, 1140, 1236, 1356};
                const wchar_t* heads[6] = {L"NOM", L"APPAREIL", L"FLUX", L"RÉSEAU", L"BATTERIE", L"ÉTAT"};
                for (int k = 0; k < 6; ++k) label(heads[k], cx[k], 450);
                ui.fill(rf(352, 488, 1488, 489), line);
                if (srcRows.empty())
                    ui.text(L"Aucune caméra : lancez Zu Camera sur un téléphone relié au même Wi-Fi.", rf(364, 500, 1480, 556), Font::Body, colors::dim);
                for (size_t r = 0; r < srcRows.size() && r < 8; ++r) {
                    const int i = srcRows[r];
                    const auto& c = cams[size_t(i)];
                    const RECT rr = camRow(int(r));
                    if (i == selIdx) ui.fill(rf(rr), Color{0.09f, 0.1f, 0.13f}, 8);
                    ui.fill(rf(float(rr.left), float(rr.bottom), float(rr.right), float(rr.bottom) + 1), line);
                    const std::string st = camStat(i);
                    const float t = float(rr.top), b = float(rr.bottom);
                    ui.textBlock(camLabel(i), rf(cx[0], t + 8, cx[1] - 10, b), Font::Button, colors::text);
                    std::wstring model = c.model;
                    { std::lock_guard<std::mutex> lk(pairing.mu); if (const Device* d = pairing.find(c.key)) if (!d->model.empty()) model = d->model; }
                    ui.textBlock(model.empty() ? L"—" : model, rf(cx[1], t + 8, cx[2] - 10, b), Font::Body, colors::text);
                    std::wstring flux = L"—";
                    if (!statField(st, "h").empty())
                        flux = L"main " + widen(statField(st, "h")) + L"p" + widen(statField(st, "fps")) + (statField(st, "proxy") == "1" ? L" + proxy 360p" : L"");
                    else if (c.stats.height)
                        flux = wfmt(L"main %dp%.0f", c.stats.height, c.stats.decodeFps) + (c.proxy ? L" + proxy" : L"");
                    const bool on = c.main && c.main->isConnected();
                    ui.textBlock(on ? flux : L"—", rf(cx[2], t + 8, cx[3] - 10, b), Font::Mono, colors::text);
                    const bool slow = c.rttMs > 60;
                    ui.textBlock(on && c.rttMs >= 0 ? wfmt(L"RTT %.0f ms · %.1f Mb/s", c.rttMs, c.stats.inputMbps) : L"—", rf(cx[3], t + 8, cx[4] - 10, b), Font::Mono, slow ? amber : colors::text);
                    const std::string bat = statField(st, "bat");
                    ui.text(on && !bat.empty() ? widen(bat) + L" %" : L"—", rf(cx[4], t, cx[5] - 10, b), Font::Body, !bat.empty() && std::atoi(bat.c_str()) < 20 ? amber : colors::text);
                    Color sc = colors::dim;
                    const std::wstring sname = stateOf(i, sc);
                    const bool plain = sname == L"Disponible" || sname == L"Reconnexion…";
                    ui.text(sname, rf(cx[5], t, cx[6] - 10, b), plain ? Font::Body : Font::Button, sc);
                    button(camBtn(int(r)), on ? L"Régler" : L"Révoquer", btn, colors::text);
                }

                // réglages de la caméra choisie
                card(kSRight);
                if (selIdx < 0) {
                    label(L"RÉGLAGES", 1530, 98);
                    ui.textBlock(L"Choisissez une caméra dans le tableau.", rf(1530, 130, 1890, 200), Font::Body, colors::dim);
                } else {
                    label(L"RÉGLAGES · " + upper(camLabel(selIdx)), 1530, 98, 370);
                    ui.fill(rf(kSPrev), Color{0.07f, 0.075f, 0.09f}, 8);
                    auto small = [&](const std::wstring& s, float x, float y) { ui.text(s, rf(x, y, x + 360, y + 26), Font::Small, colors::dim); };
                    small(L"Nom dans la production", 1530, 342);
                    field(kSrcName, focus == 51 ? selLabel : (selLabel.empty() ? std::wstring() : selLabel), focus == 51);
                    if (selLabel.empty() && focus != 51) ui.text(L"ex. BALCON, CHORALE…", rf(float(kSrcName.left) + 14, float(kSrcName.top), float(kSrcName.right), float(kSrcName.bottom)), Font::Body, colors::dim);
                    small(L"Résolution", 1530, 424);
                    small(L"Images/s", 1716, 424);
                    small(L"Codec", 1530, 504);
                    small(L"Débit plafond", 1716, 504);
                    auto select = [&](const RECT& r, const std::wstring& s, bool dim = false) {
                        ui.fill(rf(r), ui_colors::field, 8);
                        ui.frame(rf(r), line, 1.5f, 8);
                        ui.text(s, rf(float(r.left) + 14, float(r.top), float(r.right) - 30, float(r.bottom)), Font::Body, dim ? colors::dim : colors::text);
                        ui.text(L"▾", rf(float(r.right) - 30, float(r.top), float(r.right) - 8, float(r.bottom)), Font::Small, colors::dim, Align::Center);
                    };
                    select(kSRes, selDev.height ? std::to_wstring(selDev.height) + L"p" : L"Téléphone");
                    select(kSFps, std::to_wstring(selDev.fps ? selDev.fps : 30));
                    select(kSCodec, L"H.264", true);
                    select(kSBr, selDev.kbps ? wfmt(L"%d Mb/s", selDev.kbps / 1000) : L"Téléphone");
                    ui.textBlock(selDev.height ? L"Envoyé au téléphone : il relance son flux (1 à 2 s d'image figée)."
                                               : L"« Téléphone » : la qualité reste celle choisie dans Zu Camera.",
                                 rf(1530, 584, 1890, 640), Font::Small, colors::dim);
                    label(L"SI PERTE À L'ANTENNE", 1530, 648);
                    small(L"Geler la dernière image", 1530, 664);
                    select(kSFreeze, selDev.freezeMs >= 1000 ? wfmt(L"%d s", selDev.freezeMs / 1000) : wfmt(L"%d ms", selDev.freezeMs));
                    small(L"Puis", 1530, 744);
                    select(kSFall, selDev.fallback.empty() ? L"Rester figé sur la dernière image" : L"Basculer vers " + selDev.fallback);
                    ui.textBlock(L"Une caméra « à l'antenne » qui n'envoie plus d'image est remplacée automatiquement après ce délai.",
                                 rf(1530, 826, 1890, 910), Font::Small, colors::dim);
                    if (selKnown) button(kSRevoke, L"Révoquer cet appareil", btn, red, Font::Button, Color{0.4f, 0.12f, 0.12f});
                }
                ui.end();
                ++chromeCount;
            }
            gpu.ctx->CopyResource(uiTex.Get(), chromeTex.Get());
            if (selIdx >= 0 && tileFrames[size_t(selIdx)]) comp.blit(*tileFrames[size_t(selIdx)], uiTex.Get(), kSPrev);
            over.begin();
            if (selIdx >= 0) {
                const RECT& r = kSPrev;
                over.fill(rf(float(r.left), float(r.bottom) - 40, float(r.right), float(r.bottom)), Color{0, 0, 0, 0.6f});
                over.text(upper(camLabel(selIdx)), rf(float(r.left) + 12, float(r.bottom) - 40, float(r.right) - 8, float(r.bottom)), Font::Button, colors::text);
                Color sc = colors::dim;
                const std::wstring s = stateOf(selIdx, sc);
                if (s != L"Disponible" && s != L"Reconnexion…") {
                    const float w = over.measure(s, Font::Mono) + 18;
                    over.fill(rf(float(r.left), float(r.top), float(r.left) + w, float(r.top) + 28), sc, 4);
                    over.text(s, rf(float(r.left), float(r.top), float(r.left) + w, float(r.top) + 28), Font::Mono, Color{0.05f, 0.05f, 0.06f, 1}, Align::Center);
                }
                const std::string st = camStat(selIdx);
                if (!statField(st, "h").empty()) {
                    const std::wstring q = widen(statField(st, "h")) + L"p" + widen(statField(st, "fps"));
                    const float w = over.measure(q, Font::Mono) + 18;
                    over.fill(rf(float(r.right) - w, float(r.top), float(r.right), float(r.top) + 28), Color{0, 0, 0, 0.7f}, 4);
                    over.text(q, rf(float(r.right) - w, float(r.top), float(r.right), float(r.top) + 28), Font::Mono, colors::text, Align::Center);
                }
            }
            over.end();
            {
                ComPtr<ID3D11Texture2D> back;
                swap->GetBuffer(0, IID_PPV_ARGS(&back));
                gpu.ctx->CopyResource(back.Get(), uiTex.Get());
                swap->Present(1, 0);
            }
            if (n) { pgmId = cams[size_t(std::clamp(pgm, 0, n - 1))].id; pvwId = cams[size_t(std::clamp(pvw, 0, n - 1))].id; }
            mark(7);
            gStage = 8;
            perSecond();
            continue;
        }

        // --- interface
        using namespace ui_colors;
        const RECT pgmRect = pro ? kPPgm : kSPgm;
        const bool redraw = chromeDirty || gFrameNo % 3 == 0 || tr.active() || focus;
        chromeDirty = false;
        if (redraw) {
        ui.begin();
        ui.clear(Color{0.035f, 0.04f, 0.05f, 1.f});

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
        ui.fill(rf(kSrcBtn), pend.count ? blueDeep : btn, 9);
        ui.frame(rf(kSrcBtn), pend.count ? blue : line, 1.5f, 9);
        ui.text(pend.count ? L"Sources  ● " + std::to_wstring(pend.count) : L"Sources", rf(kSrcBtn), Font::Label, pend.count ? colors::text : colors::dim, Align::Center);
        button(kMedBtn, L"Médias", btn, colors::dim, Font::Label);
        button(kTitBtn, titleOn ? L"Titres ●" : L"Titres", titleOn ? redDeep : btn, titleOn ? colors::text : colors::dim, Font::Label, titleOn ? red : line);
        button(kMacBtn, macRun >= 0 ? L"Macro ▶" : L"Macros", macRun >= 0 ? Color{0.06f, 0.16f, 0.1f} : btn, macRun >= 0 ? colors::text : colors::dim, Font::Label, macRun >= 0 ? green : line);
        {
            const int ri = replayIndex(cams);
            const bool ra = ri >= 0 && pgm == ri;
            button(kRepBtn, ra ? L"Replay ●" : L"Replay", ra ? redDeep : btn, ra ? colors::text : colors::dim, Font::Label, ra ? red : line);
            button(kSetBtn, L"⚙", btn, colors::text, Font::Button);
            if (!pro) button(kSupBtn, L"📈", btn, colors::text, Font::Button);
        }
        if (std::chrono::steady_clock::now() < statusUntil)
            ui.text(status, rf(pro ? 1240 : 1296, 0, pro ? 1420 : 1470, 60), Font::Small, amber, Align::Center);
        if (pro) {
            SYSTEMTIME st;
            GetLocalTime(&st);
            wchar_t clk[16];
            swprintf(clk, 16, L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
            ui.text(clk, rf(1236, 0, 1384, 60), Font::MonoBig, colors::text, Align::Center);
            if (rec.active()) pill(1388, 12, 162, 36, L"● REC " + hms(secsRec), redDeep, red, red);
            else pill(1388, 12, 162, 36, L"○ REC", btn, colors::dim, line);
            if (liveCount()) pill(1556, 12, 130, 36, L"● DIRECT " + std::to_wstring(liveCount()), redDeep, red, red);
            else pill(1556, 12, 130, 36, L"HORS DIRECT", btn, colors::dim, line);
            ui.text(wfmt(L"CPU %.0f %%", cpu) + L" · " + std::to_wstring(lateFrames) + L" perdue" + (lateFrames > 1 ? L"s" : L""),
                    rf(1692, 0, 1906, 60), Font::Mono, colors::dim, Align::Right);
        } else {
            if (rec.active()) pill(1480, 12, 220, 38, L"● REC " + hms(secsRec), redDeep, red, red);
            if (liveCount()) pill(1712, 12, 190, 38, L"● EN DIRECT", redDeep, red, red);
            else pill(1712, 12, 190, 38, L"Hors antenne", btn, colors::text, line);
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
            button(kPCompose, L"Composer", btn, colors::text);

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
            button(kPFull, L"⛶ Plein écran", btn, colors::text);
            for (int i = 0; i < shown; ++i) {
                const RECT& r = tiles[size_t(i)];
                const auto& c = cams[size_t(i)];
                ui.fill(rf(r), colors::black, 4);
                if (i == pgm) ui.frame(rf(grow(r, 2)), red, 3, 5);
                else if (i == pvw) ui.frame(rf(grow(r, 2)), green, 3, 5);
                std::wstring left, right;
                Color lc = colors::dim;
                if (c.media) {
                    left = c.compo ? L"Scène composée · E : éditer" : c.video ? mmss(c.video->positionS()) + L" / " + mmss(c.video->durationS()) : L"Image";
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
            ui.text(L"Mélangeur ›", rf(kPMixBtn), Font::Small, blue);
            button(kAfv, cfg.afv ? L"AFV ●" : L"AFV ○", cfg.afv ? blueDeep : btn, colors::text, Font::Button, cfg.afv ? blue : line);
            button(kPfl, soloIdx >= 0 ? L"PFL " + cams[size_t(soloIdx)].name : L"PFL casque", soloIdx >= 0 ? greenDeep : btn,
                   colors::text, Font::Small, soloIdx >= 0 ? green : line);
            int strip = 0;
            for (int i = 0; i < n && strip < 13; ++i) {
                const auto& c = cams[size_t(i)];
                if (!c.main || c.compo) continue;
                const RECT r = stripRect(strip++);
                const bool muted = mixCh(c.name).s.mute, src = cfg.afv ? i == pgm : !muted;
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
            button(mm, mixer.casque.mute ? L"écoute ✕" : L"écoute", mixer.casque.mute ? white : btn, mixer.casque.mute ? colors::black : colors::text, Font::Small);
            ui.text(cfg.afv ? L"Le son suit la source à l'antenne (AFV)." : L"Son fixe : " + cfg.audioFixed + L" (clic sur une tranche pour changer)",
                    rf(1180, 898, 1780, 924), Font::Small, colors::dim, Align::Right);

            // --- macros et intercom
            card(kPMacros);
            label(L"MACROS", 22, 1030, 90);
            for (int m = 0; m < 3 && m < int(cfg.macros.size()); ++m) {
                const auto& mc = cfg.macros[size_t(m)];
                const bool run = macRun == m;
                button(kMacro[m], run ? L"■ " + mc.name : mc.name + (mc.key ? L"  " + keyName(mc.key) : L""), run ? blueDeep : btn, colors::text, Font::Button, run ? blue : line);
            }
            button(kMacEdit, L"Éditer ›", btn, colors::dim);
            label(L"INTERCOM", 1080, 1030, 110);
            if (intercom.talking()) button(kTalkBtn, L"● Vous parlez à tous", green, Color{0.01f, 0.08f, 0.04f}, Font::Button, green);
            else button(kTalkBtn, L"Parler à TOUS · F9", Color{0.07f, 0.12f, 0.08f}, colors::text, Font::Button, Color{0.15f, 0.3f, 0.18f});
            if (!icHeard.empty()) {
                std::wstring who;
                for (const auto& s : icHeard) who += (who.empty() ? L"" : L", ") + widen(s);
                ui.text(L"🔊 " + who + L" parle", rf(1490, 1014, 1900, 1072), Font::Button, green, Align::Right);
            } else ui.text(L"Enregistrements : " + outDirShort, rf(1490, 1014, 1900, 1072), Font::Small, colors::dim, Align::Right);
        } else {
            // --- SIMPLE
            ui.text(L"À L'ANTENNE", rf(24, 68, 180, 100), Font::Label, red);
            ui.text(n ? cams[size_t(pgm)].name : L"—", rf(150, 68, 560, 100), Font::Body, colors::text);
            ui.frame(rf(grow(kSPgm, 2)), red, 2.5f, 6);
            if (intercom.talking()) ui.text(L"● INTERCOM : vous parlez (relâchez F9)", rf(560, 68, 1264, 100), Font::Button, green, Align::Right);
            else if (!icHeard.empty()) {
                std::wstring who;
                for (const auto& s : icHeard) who += (who.empty() ? L"" : L", ") + widen(s);
                ui.text(L"🔊 " + who + L" parle — F9 pour répondre", rf(560, 68, 1264, 100), Font::Button, green, Align::Right);
            } else ui.text(L"Touchez une vignette : elle passe à l'antenne en fondu", rf(560, 68, 1264, 100), Font::Small, colors::dim, Align::Right);
            // --- barre d'insertion : de gros boutons clairs, une couleur par type
            {
                static const wchar_t* const icon[6] = {L"📷", L"🎬", L"🖼", L"🎵", L"T", L"⛶"};
                static const wchar_t* const name[6] = {L"Caméra", L"Vidéo", L"Image", L"Musique", L"Titre", L"Plein écran"};
                const Color tint[6] = {Color{0.23f, 0.51f, 0.96f}, Color{0.62f, 0.35f, 0.95f}, Color{0.10f, 0.72f, 0.65f},
                                       Color{0.95f, 0.38f, 0.62f}, Color{0.96f, 0.66f, 0.14f}, Color{0.55f, 0.60f, 0.70f}};
                for (int k = 0; k < 6; ++k) {
                    const RECT r = simpleInsert(k);
                    const bool on = k == 5 && (fsMenu || outPgm.isOpen() || outMv.isOpen());
                    ui.fill(rf(r), on ? Color{0.10f, 0.14f, 0.24f} : Color{0.095f, 0.10f, 0.125f}, 10);
                    ui.frame(rf(r), on ? blue : Color{0.19f, 0.20f, 0.24f}, 1.5f, 10);
                    const D2D1_RECT_F chip = rf(float(r.left) + 8, float(r.top) + 8, float(r.left) + 44, float(r.bottom) - 8);
                    ui.fill(chip, Color{tint[k].r * 0.30f, tint[k].g * 0.30f, tint[k].b * 0.30f}, 8);
                    ui.text(icon[k], chip, k == 4 ? Font::Button : Font::Normal, tint[k], Align::Center);
                    ui.text((k == 5 || k == 0 || k == 4 ? L"" : L"+ ") + std::wstring(name[k]), rf(float(r.left) + 54, float(r.top), float(r.right) - 6, float(r.bottom)), Font::Button, colors::text);
                }
            }
            for (int i = 0; i < shown; ++i) {
                ui.fill(rf(tiles[size_t(i)]), colors::black, 6);
                if (i == pgm) ui.frame(rf(grow(tiles[size_t(i)], 2)), red, 3, 7);
            }
            ui.fill(rf(addTile), Color{0.06f, 0.065f, 0.08f}, 8);
            ui.frame(rf(addTile), line, 1.5f, 8);
            ui.text(L"+", rf(float(addTile.left), float(addTile.top) + 6, float(addTile.right), float(addTile.top) + 56), Font::Large, colors::dim, Align::Center);
            ui.text(L"Ajouter un fichier", rf(float(addTile.left), float(addTile.top) + 54, float(addTile.right), float(addTile.bottom) - 6), Font::Small, colors::dim, Align::Center);

            if (adjIdx < 0) {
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
            }

            card(RECT{1288, 520, 1900, 730});
            label(L"SON", 1310, 532);
            ui.text(L"Ouvrir le mélangeur ›", rf(kSMixBtn), Font::Small, blue, Align::Right);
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
            ui.text(mixer.casque.mute ? L"écoute coupée" : mixer.status, rf(1310, 688, 1878, 716), Font::Small, colors::dim);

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
            ui.text(liveCount() ? L"● EN DIRECT · " + hms(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - liveStarted).count()) : std::wstring(L"DIFFUSER EN DIRECT"),
                    rf(kSLive), Font::Large, liveCount() ? red : colors::text, Align::Center);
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
            if (!pro && c.video && c.video->audioOnly()) {   // musique : pas d'image, une note et l'état de lecture
                over.fill(rf(float(r.left), float(r.top), float(r.right), float(r.bottom) - 30), Color{0.16f, 0.06f, 0.12f});
                over.text(c.video->paused() || c.video->ended() ? L"🎵  ▶" : L"🎵  ⏸", rf(float(r.left), float(r.top), float(r.right), float(r.bottom) - 30), Font::Large, Color{0.95f, 0.45f, 0.68f}, Align::Center);
            }
            if (c.media && !c.compo && !c.replay) {
                const D2D1_RECT_F x = rf(float(r.right) - 32, float(r.top) + 2, float(r.right) - 2, float(r.top) + 32);
                over.fill(x, Color{0, 0, 0, 0.6f}, 6);
                over.text(pro ? L"✕" : L"⚙", x, Font::Small, colors::text, Align::Center);
            }
            if (!pro && cams[size_t(i)].path == adjPath && !adjPath.empty()) over.frame(rf(grow(r, 3)), Color{0.25f, 0.55f, 1.f}, 3, 7);
        }
        if (pro) {
            obadge(float(kPPvw.left), float(kPPvw.top), L"PVW", green);
            obadge(float(kPPgm.left), float(kPPgm.top), L"PGM", red);
        } else {
            obadge(float(kSPgm.left), float(kSPgm.top), L"PGM", red);
        }
        if (!pro && adjIdx >= 0) {   // panneau « Réglages » du média (redessiné à chaque image : position, niveau)
            const Camera& c = cams[size_t(adjIdx)];
            const bool music = c.video && c.video->audioOnly();
            over.fill(rf(kAdjCard), Color{0.085f, 0.09f, 0.11f}, 14);
            over.frame(rf(kAdjCard), Color{0.25f, 0.55f, 1.f}, 2, 14);
            over.text(music ? L"RÉGLAGES · MUSIQUE" : c.video ? L"RÉGLAGES · VIDÉO" : L"RÉGLAGES · IMAGE", rf(1310, 112, 1800, 140), Font::Label, Color{0.55f, 0.72f, 1.f});
            over.text(L"✕", rf(kAdjClose), Font::Normal, colors::dim, Align::Center);
            over.text(c.name, rf(1310, 146, 1878, 196), Font::Large, colors::text);
            if (c.video) {
                const double d = std::max(0.001, c.video->durationS()), p = std::clamp(c.video->positionS(), 0.0, d);
                over.fill(rf(kAdjBar), Color{0.03f, 0.035f, 0.045f}, 6);
                over.fill(rf(float(kAdjBar.left), float(kAdjBar.top), float(kAdjBar.left) + float(kAdjBar.right - kAdjBar.left) * float(p / d), float(kAdjBar.bottom)),
                          music ? Color{0.95f, 0.38f, 0.62f} : Color{0.62f, 0.35f, 0.95f}, 6);
                over.text(mmss(p) + L" / " + mmss(d) + L"   ·   cliquez dans la barre pour aller à un moment", rf(1310, 236, 1878, 264), Font::Small, colors::dim);
                const bool playing = !c.video->paused() && !c.video->ended();
                auto btnO = [&](const RECT& r, const std::wstring& s, bool hi) {
                    over.fill(rf(r), hi ? Color{0.12f, 0.24f, 0.50f} : Color{0.13f, 0.14f, 0.17f}, 10);
                    over.frame(rf(r), hi ? Color{0.25f, 0.55f, 1.f} : Color{0.22f, 0.23f, 0.27f}, 1.5f, 10);
                    over.text(s, rf(r), Font::Button, colors::text, Align::Center);
                };
                btnO(kAdjStart, L"⏮ Début", false);
                btnO(kAdjPlay, playing ? L"⏸  Pause" : L"▶  Lecture", !playing);
                btnO(kAdjLoop, c.video->loop ? L"⟲ En boucle" : L"→ Une fois", c.video->loop);
            } else {
                over.textBlock(L"Image fixe. Touchez sa vignette (ou « À l'antenne ») pour l'afficher ; le fondu est automatique.", rf(1310, 210, 1878, 330), Font::Body, colors::dim);
            }
            if (c.video) {
                const float fd = mixCh(c.name).s.fader, v = fd <= -59.f ? 0.f : std::clamp((fd + 40.f) / 50.f, 0.f, 1.f);
                over.text(L"Volume", rf(1310, 348, 1420, 396), Font::Body, colors::dim);
                over.fill(rf(kAdjVol), Color{0.03f, 0.035f, 0.045f}, 8);
                over.fill(rf(float(kAdjVol.left), float(kAdjVol.top), float(kAdjVol.left) + float(kAdjVol.right - kAdjVol.left) * v, float(kAdjVol.bottom)), Color{0.15f, 0.70f, 0.35f}, 8);
                over.dot(float(kAdjVol.left) + float(kAdjVol.right - kAdjVol.left) * v, float(kAdjVol.top + kAdjVol.bottom) / 2, 13, colors::text);
                over.text(v <= 0 ? L"coupé" : dbText(fd) + L" dB", rf(1796, 348, 1890, 396), Font::Mono, colors::text, Align::Right);
            }
            if (music) {
                over.fill(rf(kAdjAir), Color{0.16f, 0.06f, 0.12f}, 10);
                over.textBlock(L"🎵 Fond sonore, sur toutes les images", rf(float(kAdjAir.left) + 12, float(kAdjAir.top) + 6, float(kAdjAir.right) - 8, float(kAdjAir.bottom)), Font::Small, colors::text);
            } else {
                const bool onAir = adjIdx == pgm;
                over.fill(rf(kAdjAir), onAir ? Color{0.35f, 0.06f, 0.07f} : Color{0.88f, 0.13f, 0.13f}, 10);
                over.text(onAir ? L"● À L'ANTENNE" : L"METTRE À L'ANTENNE", rf(kAdjAir), Font::Button, colors::text, Align::Center);
            }
            over.fill(rf(kAdjDel), adjConfirm ? Color{0.55f, 0.10f, 0.10f} : Color{0.13f, 0.14f, 0.17f}, 10);
            over.frame(rf(kAdjDel), adjConfirm ? red : Color{0.22f, 0.23f, 0.27f}, 1.5f, 10);
            over.text(adjConfirm ? L"Confirmer : retirer" : L"🗑  Retirer", rf(kAdjDel), Font::Button, colors::text, Align::Center);
        }
        if (fsMenu) {
            const bool many = listMonitors().size() > 1;
            const RECT box{fsMenuRect(0).left - 10, fsMenuRect(0).top - 12, fsMenuRect(0).right + 10, fsMenuRect(3).bottom + 12};
            over.fill(rf(box), Color{0.07f, 0.08f, 0.10f, 0.97f}, 12);
            over.frame(rf(box), Color{0.25f, 0.45f, 0.95f}, 1.5f, 12);
            const std::wstring items[4] = {
                outPgm.isOpen() ? L"■  Fermer la sortie PROGRAM" : (many ? L"▶  PROGRAM sur l'écran 2" : L"▶  PROGRAM sur un 2e écran (aucun branché)"),
                outMv.isOpen() ? L"■  Fermer le Multiview" : (many ? L"▦  Multiview sur l'écran 2" : L"▦  Multiview plein écran (Échap pour revenir)"),
                L"⛶  PROGRAM en plein écran ici (Échap pour revenir)",
                isFullscreen(hwnd) ? L"⤢  Quitter le plein écran de Zu (F11)" : L"⤢  Zu Régie en plein écran (F11)"};
            for (int k = 0; k < 4; ++k) {
                over.fill(rf(fsMenuRect(k)), Color{0.12f, 0.13f, 0.16f}, 8);
                over.text(items[k], rf(float(fsMenuRect(k).left) + 16, float(fsMenuRect(k).top), float(fsMenuRect(k).right), float(fsMenuRect(k).bottom)), Font::Body, colors::text);
            }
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
        perSecond();
    }

    std::printf("Arrêt...\n");
    for (size_t i = 0; i < live.size(); ++i) stopDest(i);
    stopIsos();
    if (!cfg.path.empty()) cfg.mixLines = mixer.save();
    if (!home) {   // fermeture propre : vignette, réglages, plus de session « interrompue »
        rec.stop();
        saveThumb();
        cfg.save();
        DeleteFileW(widen(sessionFile).c_str());
    }
    rec.stop();
    beacon.stop();
    if (fwThread.joinable()) fwThread.join();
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
