#include "ts.h"

#include <algorithm>
#include <cstring>

#include "h264.h"

namespace zu {

uint32_t crc32Mpeg(const uint8_t* p, size_t n) {
    static uint32_t table[256];
    static bool init = [] {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i << 24;
            for (int k = 0; k < 8; ++k) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : c << 1;
            table[i] = c;
        }
        return true;
    }();
    (void)init;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) crc = (crc << 8) ^ table[((crc >> 24) ^ p[i]) & 0xFF];
    return crc;
}

// ============================================================== démultiplexeur

void TsDemuxer::push(const uint8_t* data, size_t len) {
    // Recolle le reliquat du bloc précédent.
    if (!carry_.empty()) {
        size_t need = kTsPacket - carry_.size();
        size_t take = std::min(need, len);
        carry_.insert(carry_.end(), data, data + take);
        data += take;
        len -= take;
        if (carry_.size() < size_t(kTsPacket)) return;
        if (carry_[0] == 0x47) packet(carry_.data());
        else ++stats_.syncLosses;
        carry_.clear();
    }
    size_t i = 0;
    while (i < len) {
        if (data[i] != 0x47) { ++stats_.syncLosses; ++i; continue; }
        if (len - i < size_t(kTsPacket)) { carry_.assign(data + i, data + len); return; }
        packet(data + i);
        i += kTsPacket;
    }
}

void TsDemuxer::flush() {
    for (auto& [pid, s] : streams_)
        if (!s.pes.empty()) emit(pid, s);
}

void TsDemuxer::packet(const uint8_t* p) {
    ++stats_.packets;
    const bool pusi = p[1] & 0x40;
    const int pid = ((p[1] & 0x1F) << 8) | p[2];
    const int afc = (p[3] >> 4) & 3;
    const int cc = p[3] & 0x0F;
    if (pid == 0x1FFF) return;                     // bourrage

    size_t off = 4;
    bool randomAccess = false;
    if (afc & 2) {
        const int afLen = p[4];
        if (afLen > 0) randomAccess = p[5] & 0x40;
        off = 5 + size_t(afLen);
    }
    if (!(afc & 1) || off >= size_t(kTsPacket)) return;   // pas de charge utile
    const uint8_t* payload = p + off;
    const size_t n = kTsPacket - off;

    if (pid == 0) { if (pusi) parsePat(payload, n); return; }
    if (pid == pmtPid_) { if (pusi) parsePmt(payload, n); return; }

    auto it = streams_.find(pid);
    if (it == streams_.end()) return;
    Stream& s = it->second;

    // Continuité : une perte rend le PES courant inutilisable.
    if (s.lastCc >= 0 && cc != ((s.lastCc + 1) & 0x0F)) {
        if (cc == s.lastCc) return;               // doublon autorisé : on l'ignore
        ++stats_.ccErrors;
        s.corrupt = true;
    }
    s.lastCc = cc;

    if (pusi) {
        if (!s.pes.empty()) emit(pid, s);
        s.pes.clear();
        s.corrupt = false;
        s.randomAccess = randomAccess;
        s.expected = 0;
    } else if (s.pes.empty()) {
        return;                                    // milieu de PES sans début : on attend le suivant
    }
    s.pes.insert(s.pes.end(), payload, payload + n);
    if (s.expected == 0 && s.pes.size() >= 6) {
        const size_t pesLen = (size_t(s.pes[4]) << 8) | s.pes[5];
        if (pesLen) s.expected = 6 + pesLen;
    }
    if (s.expected && s.pes.size() >= s.expected) {
        s.pes.resize(s.expected);
        emit(pid, s);                              // PES borné complet : émission immédiate
    }
}

void TsDemuxer::parsePat(const uint8_t* payload, size_t n) {
    const size_t ptr = payload[0];
    const uint8_t* s = payload + 1 + ptr;
    if (1 + ptr + 8 > n || s[0] != 0x00) return;
    const size_t secLen = ((s[1] & 0x0F) << 8) | s[2];
    if (3 + secLen > n - 1 - ptr || secLen < 9) return;
    for (size_t i = 8; i + 4 <= 3 + secLen - 4; i += 4) {
        const int prog = (s[i] << 8) | s[i + 1];
        const int pid = ((s[i + 2] & 0x1F) << 8) | s[i + 3];
        if (prog != 0) { pmtPid_ = pid; return; }
    }
}

void TsDemuxer::parsePmt(const uint8_t* payload, size_t n) {
    const size_t ptr = payload[0];
    const uint8_t* s = payload + 1 + ptr;
    if (1 + ptr + 12 > n || s[0] != 0x02) return;
    const size_t secLen = ((s[1] & 0x0F) << 8) | s[2];
    if (3 + secLen > n - 1 - ptr) return;
    const size_t progInfo = ((s[10] & 0x0F) << 8) | s[11];
    size_t i = 12 + progInfo;
    const size_t end = 3 + secLen - 4;            // CRC exclu
    while (i + 5 <= end) {
        const int type = s[i];
        const int pid = ((s[i + 1] & 0x1F) << 8) | s[i + 2];
        const size_t esInfo = ((s[i + 3] & 0x0F) << 8) | s[i + 4];
        auto& st = streams_[pid];
        st.type = type;
        i += 5 + esInfo;
    }
}

void TsDemuxer::emit(int pid, Stream& s) {
    std::vector<uint8_t> pes;
    pes.swap(s.pes);
    s.expected = 0;
    if (s.corrupt || pes.size() < 9 || pes[0] != 0 || pes[1] != 0 || pes[2] != 1) {
        ++stats_.droppedPes;
        s.corrupt = false;
        return;
    }
    const int flags = pes[7];
    const size_t hdrLen = pes[8];
    if (9 + hdrLen > pes.size()) { ++stats_.droppedPes; return; }
    auto ts = [&](size_t at) -> int64_t {
        const uint8_t* b = pes.data() + at;
        return (int64_t(b[0] & 0x0E) << 29) | (int64_t(b[1]) << 22) | (int64_t(b[2] & 0xFE) << 14) |
               (int64_t(b[3]) << 7) | (int64_t(b[4]) >> 1);
    };
    EsFrame f;
    f.pid = pid;
    f.streamType = s.type;
    f.randomAccess = s.randomAccess;
    if ((flags & 0x80) && hdrLen >= 5) f.pts = ts(9);
    if ((flags & 0xC0) == 0xC0 && hdrLen >= 10) f.dts = ts(14);
    if (f.dts < 0) f.dts = f.pts;
    f.data.assign(pes.begin() + 9 + long(hdrLen), pes.end());
    ++stats_.frames;
    cb_(std::move(f));
}

// ============================================================== multiplexeur

namespace {
constexpr int kPmtPid = 0x1000;
constexpr int kVideoPid = 0x100;
constexpr int kAudioPid = 0x101;
const uint8_t kAud[] = {0, 0, 0, 1, 0x09, 0xF0};

void putTs(uint8_t* b, int prefix, int64_t ts) {
    const uint64_t v = uint64_t(ts) & ((1ull << 33) - 1);
    b[0] = uint8_t((prefix << 4) | (((v >> 30) & 7) << 1) | 1);
    b[1] = uint8_t(v >> 22);
    b[2] = uint8_t((((v >> 15) & 0x7F) << 1) | 1);
    b[3] = uint8_t(v >> 7);
    b[4] = uint8_t(((v & 0x7F) << 1) | 1);
}
}  // namespace

void TsMuxer::header(uint8_t* p, int pid, bool pusi, bool af) {
    p[0] = 0x47;
    p[1] = uint8_t((pusi ? 0x40 : 0) | (pid >> 8));
    p[2] = uint8_t(pid);
    p[3] = uint8_t((af ? 0x30 : 0x10) | cc_[pid]);
    cc_[pid] = (cc_[pid] + 1) & 0x0F;
}

void TsMuxer::section(int pid, const uint8_t* s, size_t n) {
    uint8_t p[kTsPacket];
    std::memset(p, 0xFF, sizeof p);
    header(p, pid, true, false);
    p[4] = 0;
    std::memcpy(p + 5, s, n);
    sink_(p, kTsPacket);
}

void TsMuxer::tables() {
    uint8_t pat[16] = {0x00, 0xB0, 13, 0x00, 0x01, 0xC1, 0, 0, 0x00, 0x01,
                       uint8_t(0xE0 | (kPmtPid >> 8)), uint8_t(kPmtPid & 0xFF)};
    uint32_t c = crc32Mpeg(pat, 12);
    pat[12] = uint8_t(c >> 24); pat[13] = uint8_t(c >> 16); pat[14] = uint8_t(c >> 8); pat[15] = uint8_t(c);
    section(0, pat, 16);

    // PMT : vidéo H.264 (porte le PCR) et, si demandé, audio AAC ADTS.
    std::vector<uint8_t> pmt = {0x02, 0xB0, 0, 0x00, 0x01, 0xC1, 0, 0,
                                uint8_t(0xE0 | (kVideoPid >> 8)), uint8_t(kVideoPid & 0xFF), 0xF0, 0x00,
                                0x1B, uint8_t(0xE0 | (kVideoPid >> 8)), uint8_t(kVideoPid & 0xFF), 0xF0, 0x00};
    if (withAudio_) pmt.insert(pmt.end(), {0x0F, uint8_t(0xE0 | (kAudioPid >> 8)), uint8_t(kAudioPid & 0xFF), 0xF0, 0x00});
    pmt[2] = uint8_t(pmt.size() - 3 + 4);   // longueur de section, CRC compris
    c = crc32Mpeg(pmt.data(), pmt.size());
    pmt.insert(pmt.end(), {uint8_t(c >> 24), uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c)});
    section(kPmtPid, pmt.data(), pmt.size());
    tablesSent_ = true;
}

void TsMuxer::writeAudio(const uint8_t* adts, size_t n, int64_t pts) {
    if (!withAudio_ || !tablesSent_ || n == 0) return;   // l'audio suit la première image vidéo (tables et PCR)
    std::vector<uint8_t> pes(14);
    pes[0] = 0; pes[1] = 0; pes[2] = 1; pes[3] = 0xC0;
    pes[6] = 0x80; pes[7] = 0x80; pes[8] = 5;
    putTs(&pes[9], 2, pts);
    pes.insert(pes.end(), adts, adts + n);
    const size_t pesLen = pes.size() - 6;
    pes[4] = uint8_t(pesLen >> 8); pes[5] = uint8_t(pesLen);
    packetize(kAudioPid, pes, -1, false);
}

void TsMuxer::packetize(int pid, const std::vector<uint8_t>& pes, int64_t pcr, bool key) {
    size_t off = 0;
    bool first = true;
    uint8_t p[kTsPacket];
    while (off < pes.size()) {
        const size_t remaining = pes.size() - off;
        const size_t minAf = first && pcr >= 0 ? 8 : 0;
        const size_t len = std::min(184 - minAf, remaining);
        const size_t af = 184 - len;
        std::memset(p, 0xFF, sizeof p);
        header(p, pid, first, af > 0);
        size_t q = 4;
        if (af > 0) {
            p[q] = uint8_t(af - 1);
            if (af >= 2) {
                const bool withPcr = first && pcr >= 0;
                p[q + 1] = uint8_t((withPcr ? 0x10 : 0) | (first && key ? 0x40 : 0));
                if (withPcr) {
                    const int64_t base = pcr / 300, ext = pcr % 300;
                    uint8_t* b = p + q + 2;
                    b[0] = uint8_t(base >> 25); b[1] = uint8_t(base >> 17); b[2] = uint8_t(base >> 9);
                    b[3] = uint8_t(base >> 1);
                    b[4] = uint8_t(((base & 1) << 7) | 0x7E | (ext >> 8)); b[5] = uint8_t(ext);
                }
            }
            q = 4 + af;
        }
        std::memcpy(p + q, pes.data() + off, len);
        off += len;
        first = false;
        sink_(p, kTsPacket);
    }
}

void TsMuxer::writeVideo(const uint8_t* au, size_t n, int64_t pts, bool key) {
    if (key || !tablesSent_) tables();
    const bool hasAud = [&] {
        bool first = true, aud = false;
        forEachNal(au, n, [&](int t, const uint8_t*, size_t) { if (first) { aud = t == 9; first = false; } });
        return aud;
    }();
    std::vector<uint8_t> pes(14);
    pes[0] = 0; pes[1] = 0; pes[2] = 1; pes[3] = 0xE0;
    pes[6] = 0x80; pes[7] = 0x80; pes[8] = 5;
    putTs(&pes[9], 2, pts);
    if (!hasAud) pes.insert(pes.end(), kAud, kAud + sizeof kAud);
    pes.insert(pes.end(), au, au + n);
    const size_t pesLen = pes.size() - 6;
    if (pesLen <= 0xFFFF) { pes[4] = uint8_t(pesLen >> 8); pes[5] = uint8_t(pesLen); }

    packetize(kVideoPid, pes, std::max<int64_t>(0, pts - 3600) * 300, key);
}

}  // namespace zu
