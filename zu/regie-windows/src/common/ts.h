// Démultiplexeur et multiplexeur MPEG-TS minimaux (portable).
// Contrat identique au muxer Kotlin de Zu Camera (spike S1).
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

namespace zu {

constexpr int kTsPacket = 188;

struct EsFrame {
    int pid = 0;
    int streamType = 0;           // 0x1B H.264, 0x0F AAC ADTS, 0x24 HEVC...
    int64_t pts = -1;             // 90 kHz, -1 si absent
    int64_t dts = -1;
    bool randomAccess = false;    // indicateur d'accès aléatoire du champ d'adaptation
    std::vector<uint8_t> data;    // charge utile PES (Annex B pour la vidéo)
};

struct TsDemuxStats {
    uint64_t packets = 0;
    uint64_t syncLosses = 0;      // octets jetés pour retrouver 0x47
    uint64_t ccErrors = 0;        // discontinuités de compteur (paquets perdus)
    uint64_t droppedPes = 0;      // PES incomplets jetés après une perte
    uint64_t frames = 0;
};

class TsDemuxer {
public:
    using Callback = std::function<void(EsFrame&&)>;
    explicit TsDemuxer(Callback cb) : cb_(std::move(cb)) {}

    // Accepte des blocs de taille quelconque (messages SRT, lectures de fichier).
    void push(const uint8_t* data, size_t len);
    // Émet les PES en attente (fin de fichier).
    void flush();
    const TsDemuxStats& stats() const { return stats_; }

private:
    struct Stream {
        int type = 0;
        int lastCc = -1;
        bool corrupt = false;
        bool randomAccess = false;
        size_t expected = 0;      // taille totale attendue du PES (0 = inconnue)
        std::vector<uint8_t> pes;
    };
    void packet(const uint8_t* p);
    void parsePat(const uint8_t* payload, size_t n);
    void parsePmt(const uint8_t* payload, size_t n);
    void emit(int pid, Stream& s);

    Callback cb_;
    TsDemuxStats stats_;
    std::vector<uint8_t> carry_;
    int pmtPid_ = -1;
    std::map<int, Stream> streams_;
};

// Multiplexeur H.264 + AAC (ADTS) facultatif, utilisé pour écrire la sortie PROGRAM encodée.
class TsMuxer {
public:
    using Sink = std::function<void(const uint8_t* data, size_t len)>;
    explicit TsMuxer(Sink sink, bool withAudio = false) : sink_(std::move(sink)), withAudio_(withAudio) {}
    void writeVideo(const uint8_t* au, size_t n, int64_t pts90k, bool keyFrame);
    // Une ou plusieurs trames AAC ADTS (ignoré si le muxer a été créé sans audio).
    void writeAudio(const uint8_t* adts, size_t n, int64_t pts90k);

private:
    void tables();
    void section(int pid, const uint8_t* s, size_t n);
    void header(uint8_t* p, int pid, bool pusi, bool af);
    void packetize(int pid, const std::vector<uint8_t>& pes, int64_t pcr, bool key);
    Sink sink_;
    bool withAudio_ = false;
    uint8_t cc_[0x2000] = {};
    bool tablesSent_ = false;
};

uint32_t crc32Mpeg(const uint8_t* p, size_t n);

}  // namespace zu
