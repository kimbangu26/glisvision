// Tests du code portable du spike S3 (démultiplexeur TS, SPS, muxer TS).
// Usage : zu_s3_tests <dossier_de_travail> [fichier_ts_kotlin_optionnel]
// ffmpeg et ffprobe doivent être dans le PATH (les tests qui en dépendent sont sinon ignorés).
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "../src/common/h264.h"
#include "../src/common/ts.h"

using namespace zu;

static int failures = 0;
#define CHECK(cond, msg)                                                         \
    do {                                                                         \
        if (!(cond)) { std::cerr << "  ÉCHEC : " << msg << "\n"; ++failures; }   \
        else std::cout << "  ok : " << msg << "\n";                              \
    } while (0)

static std::vector<uint8_t> readFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static bool have(const char* tool) {
#ifdef _WIN32
    std::string cmd = std::string("where ") + tool + " >NUL 2>&1";
#else
    std::string cmd = std::string("command -v ") + tool + " >/dev/null 2>&1";
#endif
    return std::system(cmd.c_str()) == 0;
}

static std::string capture(const std::string& cmd) {
#ifdef _WIN32
    FILE* p = _popen(cmd.c_str(), "r");
#else
    FILE* p = popen(cmd.c_str(), "r");
#endif
    if (!p) return "";
    std::string out;
    char buf[512];
    while (fgets(buf, sizeof buf, p)) out += buf;
#ifdef _WIN32
    _pclose(p);
#else
    pclose(p);
#endif
    return out;
}

// Nombre de trames ADTS contenues dans une suite de PES audio (ffmpeg en regroupe plusieurs par PES).
static size_t countAdts(const std::vector<EsFrame>& pes) {
    size_t n = 0;
    for (auto& f : pes) {
        size_t i = 0;
        while (i + 7 <= f.data.size() && f.data[i] == 0xFF && (f.data[i + 1] & 0xF0) == 0xF0) {
            size_t len = ((f.data[i + 3] & 3) << 11) | (f.data[i + 4] << 3) | (f.data[i + 5] >> 5);
            if (len < 7) break;
            ++n; i += len;
        }
    }
    return n;
}

struct Demuxed {
    std::vector<EsFrame> video, audio;
    TsDemuxStats stats;
};

static Demuxed demux(const std::vector<uint8_t>& ts, size_t chunk = 1316, bool randomChunks = false) {
    Demuxed d;
    TsDemuxer dm([&](EsFrame&& f) {
        if (f.streamType == 0x1B) d.video.push_back(std::move(f));
        else if (f.streamType == 0x0F) d.audio.push_back(std::move(f));
    });
    std::mt19937 rng(42);
    size_t i = 0;
    while (i < ts.size()) {
        size_t n = randomChunks ? 1 + rng() % 1000 : chunk;
        n = std::min(n, ts.size() - i);
        dm.push(ts.data() + i, n);
        i += n;
    }
    dm.flush();
    d.stats = dm.stats();
    return d;
}

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string kotlinTs = argc > 2 ? argv[2] : "";

    std::cout << "[1] CRC-32/MPEG-2\n";
    CHECK(crc32Mpeg(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0x0376E6E7u, "vecteur 123456789");

    if (!have("ffmpeg") || !have("ffprobe")) {
        std::cout << "ffmpeg/ffprobe absents : tests de bout en bout ignorés\n";
        return failures ? 1 : 0;
    }

    const std::string src = dir + "/s3_src_1080p.ts";
    std::cout << "[2] Démultiplexage d'un TS 1080p30 produit par ffmpeg (H.264 sans B-frames + AAC)\n";
    (void)!std::system(("ffmpeg -y -v error -f lavfi -i testsrc2=size=1920x1080:rate=30 -f lavfi -i sine=frequency=1000:sample_rate=48000 "
                 "-t 2 -c:v libx264 -preset ultrafast -bf 0 -g 30 -c:a aac -b:a 128k -f mpegts \"" + src + "\"").c_str());
    auto ts = readFile(src);
    CHECK(!ts.empty(), "fichier source généré");
    auto d = demux(ts);
    CHECK(d.video.size() == 60, "60 unités d'accès vidéo (obtenu " + std::to_string(d.video.size()) + ")");
    CHECK(countAdts(d.audio) >= 90, "trames AAC présentes : " + std::to_string(countAdts(d.audio)) + " dans " + std::to_string(d.audio.size()) + " PES");
    CHECK(d.stats.ccErrors == 0 && d.stats.droppedPes == 0, "aucune discontinuité ni PES jeté");
    bool monotonic = true;
    for (size_t i = 1; i < d.video.size(); ++i)
        if (d.video[i].pts - d.video[i - 1].pts != 3000) monotonic = false;
    CHECK(monotonic, "PTS vidéo réguliers (3000 ticks à 30 i/s)");
    SpsInfo sps;
    CHECK(!d.video.empty() && findSps(d.video[0].data.data(), d.video[0].data.size(), sps) &&
              sps.width == 1920 && sps.height == 1080,
          "SPS lu : " + std::to_string(sps.width) + "x" + std::to_string(sps.height) + " (recadrage 1088 -> 1080)");
    CHECK(!d.video.empty() && isKeyFrame(d.video[0].data.data(), d.video[0].data.size()), "1re unité = image clé (IDR)");

    std::cout << "[3] Robustesse : blocs de taille aléatoire (1 à 1000 octets)\n";
    auto d2 = demux(ts, 0, true);
    CHECK(d2.video.size() == 60 && d2.audio.size() == d.audio.size(), "mêmes résultats qu'en blocs de 1316 octets");

    std::cout << "[4] Perte d'un paquet vidéo -> compteur de continuité\n";
    {
        auto lossy = ts;
        // Retire le 50e paquet portant le PID vidéo
        int seen = 0;
        int videoPid = d.video.empty() ? -1 : d.video[0].pid;
        for (size_t i = 0; i + kTsPacket <= lossy.size(); i += kTsPacket) {
            int pid = ((lossy[i + 1] & 0x1F) << 8) | lossy[i + 2];
            if (pid == videoPid && ++seen == 50) { lossy.erase(lossy.begin() + long(i), lossy.begin() + long(i + kTsPacket)); break; }
        }
        auto d3 = demux(lossy);
        CHECK(d3.stats.ccErrors == 1, "1 discontinuité détectée");
        CHECK(d3.video.size() == 59, "l'image endommagée est jetée, pas transmise au décodeur");
    }

    std::cout << "[5] Muxer C++ : remultiplexage de la vidéo et validation ffprobe/ffmpeg\n";
    {
        const std::string out = dir + "/s3_remux.ts";
        std::ofstream f(out, std::ios::binary);
        TsMuxer mux([&](const uint8_t* p, size_t n) { f.write(reinterpret_cast<const char*>(p), long(n)); });
        for (auto& v : d.video) mux.writeVideo(v.data.data(), v.data.size(), v.pts, isKeyFrame(v.data.data(), v.data.size()));
        f.close();
        std::string probe = capture("ffprobe -v error -select_streams v:0 -count_frames -show_entries stream=codec_name,width,height,nb_read_frames -of csv=p=0 \"" + out + "\"");
        CHECK(probe.find("h264,1920,1080,60") != std::string::npos, "ffprobe : h264,1920,1080,60");
        std::string dec = capture("ffmpeg -v error -i \"" + out + "\" -f null - 2>&1");
        CHECK(dec.empty(), "décodage complet sans erreur");
        auto again = demux(readFile(out));
        CHECK(again.video.size() == 60, "aller-retour muxer C++ -> démultiplexeur C++");
    }

    if (!kotlinTs.empty()) {
        std::cout << "[6] Interopérabilité : flux produit par le muxer Kotlin de Zu Camera\n";
        auto k = readFile(kotlinTs);
        if (k.empty()) {
            std::cout << "  (fichier absent : " << kotlinTs << ")\n";
        } else {
            auto dk = demux(k);
            SpsInfo s2;
            CHECK(dk.video.size() == 120, "120 images (obtenu " + std::to_string(dk.video.size()) + ")");
            CHECK(dk.audio.size() == 189, "189 trames AAC (obtenu " + std::to_string(dk.audio.size()) + ")");
            CHECK(!dk.video.empty() && findSps(dk.video[0].data.data(), dk.video[0].data.size(), s2) && s2.width == 640 && s2.height == 360,
                  "SPS 640x360");
            CHECK(dk.stats.ccErrors == 0 && dk.stats.droppedPes == 0, "aucune erreur");
        }
    }

    std::cout << (failures ? "ÉCHECS : " + std::to_string(failures) : std::string("TOUS LES TESTS PASSENT")) << "\n";
    return failures ? 1 : 0;
}
