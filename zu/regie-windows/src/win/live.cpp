#include "live.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#define SECURITY_WIN32
#include <security.h>
#include <schannel.h>
#include <windows.h>

#include <srt.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>

#include "../common/h264.h"
#include "../common/ts.h"

namespace zu {
namespace {

// ---------------------------------------------------------------- liaison TCP, chiffrée ou non (Schannel)

class Conn {
public:
    ~Conn() { close(); }

    bool open(const std::string& host, int port, bool tls, std::string& err) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) { err = "adresse introuvable : " + host; return false; }
        s_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        u_long nb = 1;
        ioctlsocket(s_, FIONBIO, &nb);
        connect(s_, res->ai_addr, int(res->ai_addrlen));
        freeaddrinfo(res);
        fd_set w, e;
        FD_ZERO(&w); FD_SET(s_, &w);
        FD_ZERO(&e); FD_SET(s_, &e);
        timeval tv{6, 0};
        if (select(0, nullptr, &w, &e, &tv) <= 0 || FD_ISSET(s_, &e)) { err = "connexion refusée par le serveur (délai dépassé)"; close(); return false; }
        nb = 0;
        ioctlsocket(s_, FIONBIO, &nb);
        BOOL one = TRUE;
        setsockopt(s_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        DWORD to = 5000;   // un envoi bloqué plus de 5 s = liaison morte : on reconnecte
        setsockopt(s_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
        int buf = 1 << 20;
        setsockopt(s_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf), sizeof buf);
        tls_ = tls;
        if (tls && !handshake(host, err)) { close(); return false; }
        return true;
    }

    void close() {
        if (haveCtx_) { DeleteSecurityContext(&ctx_); haveCtx_ = false; }
        if (haveCred_) { FreeCredentialsHandle(&cred_); haveCred_ = false; }
        if (s_ != INVALID_SOCKET) { closesocket(s_); s_ = INVALID_SOCKET; }
    }

    bool send(const uint8_t* p, size_t n) {
        if (!tls_) return rawSend(p, n);
        while (n) {
            const size_t part = std::min<size_t>(n, sizes_.cbMaximumMessage);
            std::vector<uint8_t> b(sizes_.cbHeader + part + sizes_.cbTrailer);
            std::memcpy(b.data() + sizes_.cbHeader, p, part);
            SecBuffer sb[4] = {{sizes_.cbHeader, SECBUFFER_STREAM_HEADER, b.data()},
                               {ULONG(part), SECBUFFER_DATA, b.data() + sizes_.cbHeader},
                               {sizes_.cbTrailer, SECBUFFER_STREAM_TRAILER, b.data() + sizes_.cbHeader + part},
                               {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc d{SECBUFFER_VERSION, 4, sb};
            if (EncryptMessage(&ctx_, 0, &d, 0) != SEC_E_OK) return false;
            if (!rawSend(b.data(), sb[0].cbBuffer + sb[1].cbBuffer + sb[2].cbBuffer)) return false;
            p += part;
            n -= part;
        }
        return true;
    }

    // > 0 : octets lus ; 0 : rien dans le délai ; -1 : liaison fermée
    int recv(uint8_t* p, size_t n, int timeoutMs) {
        if (!tls_) return rawRecv(p, n, timeoutMs);
        while (plain_.empty()) {
            if (!raw_.empty()) {
                SecBuffer sb[4] = {{ULONG(raw_.size()), SECBUFFER_DATA, raw_.data()}, {0, SECBUFFER_EMPTY, nullptr},
                                   {0, SECBUFFER_EMPTY, nullptr}, {0, SECBUFFER_EMPTY, nullptr}};
                SecBufferDesc d{SECBUFFER_VERSION, 4, sb};
                const SECURITY_STATUS r = DecryptMessage(&ctx_, &d, 0, nullptr);
                if (r == SEC_E_OK) {
                    std::vector<uint8_t> extra;
                    for (auto& b : sb) {
                        if (b.BufferType == SECBUFFER_DATA) plain_.insert(plain_.end(), static_cast<uint8_t*>(b.pvBuffer), static_cast<uint8_t*>(b.pvBuffer) + b.cbBuffer);
                        if (b.BufferType == SECBUFFER_EXTRA) extra.assign(static_cast<uint8_t*>(b.pvBuffer), static_cast<uint8_t*>(b.pvBuffer) + b.cbBuffer);
                    }
                    raw_ = std::move(extra);
                    continue;
                }
                if (r == SEC_I_CONTEXT_EXPIRED) return -1;
                if (r != SEC_E_INCOMPLETE_MESSAGE) return -1;
            }
            uint8_t tmp[16384];
            const int k = rawRecv(tmp, sizeof tmp, timeoutMs);
            if (k <= 0) return k;
            raw_.insert(raw_.end(), tmp, tmp + k);
        }
        const size_t k = std::min(n, plain_.size());
        std::memcpy(p, plain_.data(), k);
        plain_.erase(plain_.begin(), plain_.begin() + std::ptrdiff_t(k));
        return int(k);
    }

private:
    bool rawSend(const uint8_t* p, size_t n) {
        while (n) {
            const int k = ::send(s_, reinterpret_cast<const char*>(p), int(std::min<size_t>(n, 1 << 20)), 0);
            if (k <= 0) return false;
            p += k;
            n -= size_t(k);
        }
        return true;
    }
    int rawRecv(uint8_t* p, size_t n, int timeoutMs) {
        fd_set r;
        FD_ZERO(&r);
        FD_SET(s_, &r);
        timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
        const int sel = select(0, &r, nullptr, nullptr, &tv);
        if (sel < 0) return -1;
        if (sel == 0) return 0;
        const int k = ::recv(s_, reinterpret_cast<char*>(p), int(n), 0);
        return k > 0 ? k : -1;
    }

    bool handshake(const std::string& host, std::string& err) {
        SCHANNEL_CRED sc{};
        sc.dwVersion = SCHANNEL_CRED_VERSION;
        sc.dwFlags = SCH_CRED_AUTO_CRED_VALIDATION | SCH_USE_STRONG_CRYPTO | SCH_CRED_NO_DEFAULT_CREDS;
        wchar_t pkg[] = UNISP_NAME_W;
        if (AcquireCredentialsHandleW(nullptr, pkg, SECPKG_CRED_OUTBOUND, nullptr, &sc, nullptr, nullptr, &cred_, nullptr) != SEC_E_OK) {
            err = "TLS indisponible sur ce PC";
            return false;
        }
        haveCred_ = true;
        std::wstring whost(host.begin(), host.end());
        const DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
        DWORD outFlags = 0;
        bool first = true, needRead = false;
        for (int round = 0; round < 40; ++round) {
            if (needRead || (!first && raw_.empty())) {
                uint8_t tmp[16384];
                const int k = rawRecv(tmp, sizeof tmp, 6000);
                if (k <= 0) { err = "échec de la négociation TLS (le serveur ne répond pas)"; return false; }
                raw_.insert(raw_.end(), tmp, tmp + k);
            }
            SecBuffer in[2] = {{ULONG(raw_.size()), SECBUFFER_TOKEN, raw_.data()}, {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc inDesc{SECBUFFER_VERSION, 2, in};
            SecBuffer out[1] = {{0, SECBUFFER_TOKEN, nullptr}};
            SecBufferDesc outDesc{SECBUFFER_VERSION, 1, out};
            const SECURITY_STATUS r = InitializeSecurityContextW(&cred_, first ? nullptr : &ctx_, whost.data(), flags, 0, 0, first ? nullptr : &inDesc, 0,
                                                                 first ? &ctx_ : nullptr, &outDesc, &outFlags, nullptr);
            if (first) haveCtx_ = true;
            first = false;
            if (r == SEC_E_INCOMPLETE_MESSAGE) { needRead = true; continue; }
            if (out[0].cbBuffer && out[0].pvBuffer) {
                const bool ok = rawSend(static_cast<uint8_t*>(out[0].pvBuffer), out[0].cbBuffer);
                FreeContextBuffer(out[0].pvBuffer);
                if (!ok) { err = "échec de la négociation TLS (envoi)"; return false; }
            }
            if (in[1].BufferType == SECBUFFER_EXTRA && in[1].cbBuffer) {
                raw_.erase(raw_.begin(), raw_.end() - std::ptrdiff_t(in[1].cbBuffer));
                needRead = false;
            } else if (round > 0 || r != SEC_I_CONTINUE_NEEDED) {
                raw_.clear();
                needRead = true;
            } else {
                needRead = true;
            }
            if (r == SEC_E_OK) {
                QueryContextAttributesW(&ctx_, SECPKG_ATTR_STREAM_SIZES, &sizes_);
                return true;
            }
            if (r == SEC_I_CONTINUE_NEEDED || r == SEC_I_INCOMPLETE_CREDENTIALS) continue;
            char b[96];
            std::snprintf(b, sizeof b, "échec de la négociation TLS (0x%08lX)", static_cast<unsigned long>(r));
            err = b;
            return false;
        }
        err = "échec de la négociation TLS";
        return false;
    }

    SOCKET s_ = INVALID_SOCKET;
    bool tls_ = false, haveCred_ = false, haveCtx_ = false;
    CredHandle cred_{};
    CtxtHandle ctx_{};
    SecPkgContext_StreamSizes sizes_{};
    std::vector<uint8_t> raw_, plain_;
};

// ---------------------------------------------------------------- AMF0

void amfStr(std::vector<uint8_t>& b, const std::string& s) {
    b.push_back(0x02);
    b.push_back(uint8_t(s.size() >> 8));
    b.push_back(uint8_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
void amfKey(std::vector<uint8_t>& b, const std::string& s) {
    b.push_back(uint8_t(s.size() >> 8));
    b.push_back(uint8_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
void amfNum(std::vector<uint8_t>& b, double v) {
    uint64_t u;
    std::memcpy(&u, &v, 8);
    b.push_back(0x00);
    for (int i = 7; i >= 0; --i) b.push_back(uint8_t(u >> (i * 8)));
}
void amfBool(std::vector<uint8_t>& b, bool v) { b.push_back(0x01); b.push_back(v ? 1 : 0); }
void amfNull(std::vector<uint8_t>& b) { b.push_back(0x05); }
void amfObjEnd(std::vector<uint8_t>& b) { b.insert(b.end(), {0, 0, 9}); }

struct AmfVal {
    int type = -1;
    double num = 0;
    std::string str;
    std::map<std::string, AmfVal> obj;
};
bool amfRead(const uint8_t*& p, const uint8_t* e, AmfVal& v, int depth = 0) {
    if (p >= e || depth > 8) return false;
    v.type = *p++;
    auto u16 = [&](size_t& out) { if (e - p < 2) return false; out = size_t(p[0] << 8 | p[1]); p += 2; return true; };
    switch (v.type) {
        case 0x00: {
            if (e - p < 8) return false;
            uint64_t u = 0;
            for (int i = 0; i < 8; ++i) u = (u << 8) | p[i];
            std::memcpy(&v.num, &u, 8);
            p += 8;
            return true;
        }
        case 0x01: if (p >= e) return false; v.num = *p++; return true;
        case 0x02: {
            size_t n;
            if (!u16(n) || size_t(e - p) < n) return false;
            v.str.assign(reinterpret_cast<const char*>(p), n);
            p += n;
            return true;
        }
        case 0x03:
        case 0x08: {
            if (v.type == 0x08) { if (e - p < 4) return false; p += 4; }
            for (;;) {
                size_t n;
                if (!u16(n)) return false;
                if (n == 0) { if (p < e && *p == 9) { ++p; return true; } return false; }
                if (size_t(e - p) < n) return false;
                std::string k(reinterpret_cast<const char*>(p), n);
                p += n;
                AmfVal child;
                if (!amfRead(p, e, child, depth + 1)) return false;
                v.obj[k] = child;
            }
        }
        case 0x05:
        case 0x06: return true;
        default: return false;
    }
}

// ---------------------------------------------------------------- RTMP (publication)

class Rtmp {
public:
    explicit Rtmp(Conn& c) : c_(c) {}
    std::string error;

    bool connectAndPublish(const std::string& tcUrl, const std::string& app, const std::string& key) {
        // poignée de main simple (C0 C1 / S0 S1 S2 / C2)
        std::vector<uint8_t> c01(1 + 1536, 0);
        c01[0] = 3;
        for (size_t i = 9; i < c01.size(); ++i) c01[i] = uint8_t(rand());
        if (!c_.send(c01.data(), c01.size())) return fail("connexion coupée pendant la poignée de main");
        std::vector<uint8_t> s012;
        if (!readExact(s012, 1 + 1536 + 1536, 8000)) return fail("le serveur ne répond pas (poignée de main RTMP)");
        if (!c_.send(s012.data() + 1, 1536)) return fail("connexion coupée pendant la poignée de main");

        std::vector<uint8_t> cs = {0, 0, 0x10, 0};   // taille de bloc 4096
        sendMsg(2, 1, 0, 0, cs);
        outChunk_ = 4096;

        std::vector<uint8_t> m;
        amfStr(m, "connect");
        amfNum(m, 1);
        m.push_back(0x03);
        amfKey(m, "app"); amfStr(m, app);
        amfKey(m, "type"); amfStr(m, "nonprivate");
        amfKey(m, "flashVer"); amfStr(m, "FMLE/3.0 (compatible; Zu Regie)");
        amfKey(m, "tcUrl"); amfStr(m, tcUrl);
        amfObjEnd(m);
        sendMsg(3, 20, 0, 0, m);
        if (!waitResult(1, nullptr)) return false;

        for (auto [name, txn] : {std::pair<const char*, int>{"releaseStream", 2}, {"FCPublish", 3}}) {
            m.clear();
            amfStr(m, name);
            amfNum(m, txn);
            amfNull(m);
            amfStr(m, key);
            sendMsg(3, 20, 0, 0, m);
        }
        m.clear();
        amfStr(m, "createStream");
        amfNum(m, 4);
        amfNull(m);
        sendMsg(3, 20, 0, 0, m);
        double sid = 1;
        if (!waitResult(4, &sid)) return false;
        streamId_ = uint32_t(sid);

        m.clear();
        amfStr(m, "publish");
        amfNum(m, 5);
        amfNull(m);
        amfStr(m, key);
        amfStr(m, "live");
        sendMsg(8, 20, streamId_, 0, m);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < until) {
            Msg msg;
            const int r = readMsg(msg, 500);
            if (r < 0) return fail(error.empty() ? "le serveur a fermé la connexion (clé de diffusion refusée ?)" : error);
            if (r == 0) continue;
            if (published_) return true;
            if (!error.empty()) return false;
        }
        return fail("pas de réponse du serveur à la publication");
    }

    bool metadata(int w, int h, int fps, double kbps) {
        std::vector<uint8_t> m;
        amfStr(m, "@setDataFrame");
        amfStr(m, "onMetaData");
        m.push_back(0x08);
        m.insert(m.end(), {0, 0, 0, 8});
        amfKey(m, "width"); amfNum(m, w);
        amfKey(m, "height"); amfNum(m, h);
        amfKey(m, "framerate"); amfNum(m, fps);
        amfKey(m, "videocodecid"); amfNum(m, 7);
        amfKey(m, "videodatarate"); amfNum(m, kbps);
        amfKey(m, "audiocodecid"); amfNum(m, 10);
        amfKey(m, "stereo"); amfBool(m, false);
        amfKey(m, "encoder"); amfStr(m, "Zu Regie");
        amfObjEnd(m);
        return sendMsg(5, 18, streamId_, 0, m);
    }

    // Unité Annex B -> séquence AVC (SPS/PPS) au besoin, puis NAL en longueur préfixée.
    bool video(const uint8_t* au, size_t n, uint32_t ms, bool key) {
        std::vector<uint8_t> sps, pps, body;
        forEachNal(au, n, [&](int t, const uint8_t* p, size_t len) {
            if (t == 7) sps.assign(p, p + len);
            else if (t == 8) pps.assign(p, p + len);
            else if (t != 9) {
                body.push_back(uint8_t(len >> 24)); body.push_back(uint8_t(len >> 16));
                body.push_back(uint8_t(len >> 8)); body.push_back(uint8_t(len));
                body.insert(body.end(), p, p + len);
            }
        });
        if (!sps.empty() && !pps.empty() && sps.size() >= 4 && (sps != sps_ || pps != pps_)) {
            sps_ = sps;
            pps_ = pps;
            std::vector<uint8_t> h = {0x17, 0, 0, 0, 0, 1, sps[1], sps[2], sps[3], 0xFF, 0xE1,
                                      uint8_t(sps.size() >> 8), uint8_t(sps.size())};
            h.insert(h.end(), sps.begin(), sps.end());
            h.push_back(1);
            h.push_back(uint8_t(pps.size() >> 8));
            h.push_back(uint8_t(pps.size()));
            h.insert(h.end(), pps.begin(), pps.end());
            if (!sendMsg(6, 9, streamId_, ms, h)) return false;
        }
        if (sps_.empty() || body.empty()) return true;   // rien à envoyer avant la première image clé
        std::vector<uint8_t> m = {uint8_t(key ? 0x17 : 0x27), 1, 0, 0, 0};
        m.insert(m.end(), body.begin(), body.end());
        return sendMsg(6, 9, streamId_, ms, m);
    }

    // Une ou plusieurs trames ADTS -> configuration AAC (une fois) puis trames brutes.
    bool audio(const uint8_t* p, size_t n, uint32_t ms) {
        size_t i = 0;
        while (i + 7 <= n) {
            if (p[i] != 0xFF || (p[i + 1] & 0xF0) != 0xF0) return true;
            const size_t len = size_t((p[i + 3] & 3) << 11 | p[i + 4] << 3 | p[i + 5] >> 5);
            const size_t hdr = (p[i + 1] & 1) ? 7 : 9;
            if (len < hdr || i + len > n) return true;
            if (!aacSent_) {
                const int obj = (p[i + 2] >> 6) + 1, freq = (p[i + 2] >> 2) & 0xF, ch = ((p[i + 2] & 1) << 2) | (p[i + 3] >> 6);
                const uint16_t asc = uint16_t(obj << 11 | freq << 7 | ch << 3);
                std::vector<uint8_t> h = {0xAF, 0, uint8_t(asc >> 8), uint8_t(asc)};
                if (!sendMsg(4, 8, streamId_, ms, h)) return false;
                aacSent_ = true;
            }
            std::vector<uint8_t> m = {0xAF, 1};
            m.insert(m.end(), p + i + hdr, p + i + len);
            if (!sendMsg(4, 8, streamId_, ms, m)) return false;
            i += len;
        }
        return true;
    }

    // Messages du serveur pendant la diffusion (ping, erreurs) ; faux si la liaison est morte.
    bool poll() {
        for (int k = 0; k < 8; ++k) {
            Msg m;
            const int r = readMsg(m, 0);
            if (r < 0) return false;
            if (r == 0) return true;
        }
        return true;
    }

private:
    struct Msg { uint8_t type = 0; uint32_t sid = 0, ts = 0; std::vector<uint8_t> data; };
    struct InState { uint32_t ts = 0, len = 0, delta = 0, sid = 0; uint8_t type = 0; bool ext = false; std::vector<uint8_t> buf; };

    bool fail(const std::string& e) { if (error.empty()) error = e; return false; }

    bool readExact(std::vector<uint8_t>& out, size_t n, int timeoutMs) {
        out.clear();
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (out.size() < n) {
            if (!rx_.empty()) {
                const size_t k = std::min(n - out.size(), rx_.size());
                out.insert(out.end(), rx_.begin(), rx_.begin() + std::ptrdiff_t(k));
                rx_.erase(rx_.begin(), rx_.begin() + std::ptrdiff_t(k));
                continue;
            }
            if (std::chrono::steady_clock::now() > until) return false;
            uint8_t tmp[8192];
            const int r = c_.recv(tmp, sizeof tmp, 500);
            if (r < 0) return false;
            rx_.insert(rx_.end(), tmp, tmp + std::max(0, r));
        }
        return true;
    }

    bool sendMsg(int csid, uint8_t type, uint32_t sid, uint32_t ts, const std::vector<uint8_t>& payload) {
        const bool ext = ts >= 0xFFFFFF;
        const uint32_t t24 = ext ? 0xFFFFFF : ts;
        std::vector<uint8_t> b;
        b.reserve(payload.size() + payload.size() / outChunk_ * 5 + 20);
        b.push_back(uint8_t(csid));
        b.insert(b.end(), {uint8_t(t24 >> 16), uint8_t(t24 >> 8), uint8_t(t24)});
        b.insert(b.end(), {uint8_t(payload.size() >> 16), uint8_t(payload.size() >> 8), uint8_t(payload.size())});
        b.push_back(type);
        b.insert(b.end(), {uint8_t(sid), uint8_t(sid >> 8), uint8_t(sid >> 16), uint8_t(sid >> 24)});
        auto extTs = [&] { if (ext) b.insert(b.end(), {uint8_t(ts >> 24), uint8_t(ts >> 16), uint8_t(ts >> 8), uint8_t(ts)}); };
        extTs();
        for (size_t off = 0; off < payload.size(); off += outChunk_) {
            if (off) { b.push_back(uint8_t(0xC0 | csid)); extTs(); }
            const size_t k = std::min<size_t>(outChunk_, payload.size() - off);
            b.insert(b.end(), payload.begin() + std::ptrdiff_t(off), payload.begin() + std::ptrdiff_t(off + k));
        }
        return c_.send(b.data(), b.size());
    }

    // 1 : message reçu et traité ; 0 : rien dans le délai ; -1 : liaison fermée
    int readMsg(Msg& out, int timeoutMs) {
        for (;;) {
            const int r = parseChunk(out);
            if (r == 1) { handle(out); return 1; }
            if (r < 0) return -1;
            if (r == 2) continue;   // bloc consommé, message incomplet
            uint8_t tmp[16384];
            const int k = c_.recv(tmp, sizeof tmp, timeoutMs);
            if (k <= 0) return k;
            rx_.insert(rx_.end(), tmp, tmp + k);
            timeoutMs = std::min(timeoutMs, 200);
        }
    }

    // 1 : message complet ; 2 : bloc consommé ; 0 : il manque des octets ; -1 : flux incohérent
    int parseChunk(Msg& out) {
        if (rx_.empty()) return 0;
        size_t p = 0;
        const int fmt = rx_[0] >> 6;
        int csid = rx_[0] & 0x3F;
        p = 1;
        if (csid == 0) { if (rx_.size() < 2) return 0; csid = 64 + rx_[1]; p = 2; }
        else if (csid == 1) { if (rx_.size() < 3) return 0; csid = 64 + rx_[1] + rx_[2] * 256; p = 3; }
        static const int mh[4] = {11, 7, 3, 0};
        if (rx_.size() < p + size_t(mh[fmt])) return 0;
        InState& st = in_[csid];
        InState next = st;
        const uint8_t* h = rx_.data() + p;
        uint32_t field = 0;
        if (fmt <= 2) field = uint32_t(h[0] << 16 | h[1] << 8 | h[2]);
        if (fmt <= 1) { next.len = uint32_t(h[3] << 16 | h[4] << 8 | h[5]); next.type = h[6]; }
        if (fmt == 0) next.sid = uint32_t(h[7] | h[8] << 8 | h[9] << 16 | h[10] << 24);
        p += size_t(mh[fmt]);
        if (fmt <= 2) next.ext = field == 0xFFFFFF;
        if (next.ext) {
            if (rx_.size() < p + 4) return 0;
            field = uint32_t(rx_[p] << 24 | rx_[p + 1] << 16 | rx_[p + 2] << 8 | rx_[p + 3]);
            p += 4;
        }
        const bool fresh = st.buf.empty();
        if (fmt == 0) next.ts = field;
        else if (fmt <= 2) { next.delta = field; next.ts = st.ts + field; }
        else if (fresh) next.ts = st.ts + st.delta;
        if (next.len > (64u << 20)) return -1;
        const size_t k = std::min<size_t>(inChunk_, next.len - next.buf.size());
        if (rx_.size() < p + k) return 0;
        next.buf.insert(next.buf.end(), rx_.begin() + std::ptrdiff_t(p), rx_.begin() + std::ptrdiff_t(p + k));
        rx_.erase(rx_.begin(), rx_.begin() + std::ptrdiff_t(p + k));
        st = std::move(next);
        if (st.buf.size() < st.len) return 2;
        out.type = st.type;
        out.sid = st.sid;
        out.ts = st.ts;
        out.data = std::move(st.buf);
        st.buf.clear();
        return 1;
    }

    void handle(const Msg& m) {
        const auto& d = m.data;
        if (m.type == 1 && d.size() >= 4) inChunk_ = std::max<uint32_t>(1, uint32_t(d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3]) & 0x7FFFFFFF);
        else if (m.type == 4 && d.size() >= 6 && d[0] == 0 && d[1] == 6) {   // ping -> réponse
            std::vector<uint8_t> pong = {0, 7, d[2], d[3], d[4], d[5]};
            sendMsg(2, 4, 0, 0, pong);
        } else if (m.type == 20) {
            const uint8_t* p = d.data();
            const uint8_t* e = p + d.size();
            AmfVal name, txn;
            if (!amfRead(p, e, name) || !amfRead(p, e, txn)) return;
            std::vector<AmfVal> rest;
            for (AmfVal v; p < e && amfRead(p, e, v);) { rest.push_back(v); v = AmfVal{}; }
            if (name.str == "_result") {
                lastResult_ = int(txn.num);
                resultNum_ = 0;
                for (auto& v : rest) if (v.type == 0) resultNum_ = v.num;
            } else if (name.str == "_error") {
                std::string desc;
                for (auto& v : rest) if (v.obj.count("description")) desc = v.obj["description"].str;
                fail("refusé par le serveur" + (desc.empty() ? std::string() : " : " + desc));
            } else if (name.str == "onStatus") {
                for (auto& v : rest) {
                    if (!v.obj.count("code")) continue;
                    const std::string code = v.obj["code"].str, level = v.obj.count("level") ? v.obj["level"].str : "";
                    if (code == "NetStream.Publish.Start") published_ = true;
                    else if (level == "error" || code.find("Failed") != std::string::npos || code.find("BadName") != std::string::npos)
                        fail("refusé par le serveur : " + code + (v.obj.count("description") ? " (" + v.obj["description"].str + ")" : ""));
                }
            }
        }
    }

    bool waitResult(int txn, double* num) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < until) {
            Msg m;
            const int r = readMsg(m, 500);
            if (r < 0) return fail(error.empty() ? "le serveur a fermé la connexion" : error);
            if (!error.empty()) return false;
            if (lastResult_ == txn) { if (num) *num = resultNum_; return true; }
        }
        return fail("pas de réponse du serveur RTMP");
    }

    Conn& c_;
    std::vector<uint8_t> rx_;
    std::map<int, InState> in_;
    uint32_t inChunk_ = 128, outChunk_ = 128, streamId_ = 1;
    int lastResult_ = -1;
    double resultNum_ = 0;
    bool published_ = false, aacSent_ = false;
    std::vector<uint8_t> sps_, pps_;
};

struct Url { std::string scheme, host, app, query; int port = 0; };
Url parseUrl(const std::string& u) {
    Url r;
    const auto s = u.find("://");
    if (s == std::string::npos) return r;
    r.scheme = u.substr(0, s);
    std::string rest = u.substr(s + 3);
    if (const auto q = rest.find('?'); q != std::string::npos) { r.query = rest.substr(q + 1); rest = rest.substr(0, q); }
    const auto slash = rest.find('/');
    std::string hp = rest.substr(0, slash);
    r.app = slash == std::string::npos ? "" : rest.substr(slash + 1);
    while (!r.app.empty() && r.app.back() == '/') r.app.pop_back();
    if (const auto c = hp.rfind(':'); c != std::string::npos) { r.port = std::atoi(hp.c_str() + c + 1); hp = hp.substr(0, c); }
    r.host = hp;
    if (!r.port) r.port = r.scheme == "rtmps" ? 443 : r.scheme == "rtmp" ? 1935 : 9000;
    return r;
}
std::string queryValue(const std::string& q, const std::string& k) {
    size_t p = 0;
    while (p <= q.size()) {
        const size_t e = std::min(q.find('&', p), q.size());
        if (q.compare(p, k.size() + 1, k + "=") == 0) return q.substr(p + k.size() + 1, e - p - k.size() - 1);
        p = e + 1;
    }
    return {};
}

}  // namespace

// ---------------------------------------------------------------- destination

LiveDestination::LiveDestination(std::string url, std::string key) : url_(std::move(url)), key_(std::move(key)) {}

void LiveDestination::start() {
    if (running_) return;
    running_ = true;
    {
        std::lock_guard<std::mutex> lk(mu_);
        q_.clear();
        waitKey_ = true;
        st_ = LiveStatus{};
        st_.state = LiveStatus::Connecting;
        downSince_ = lastStat_ = std::chrono::steady_clock::now();
        sentAtStat_ = sent_ = 0;
    }
    thread_ = std::thread([this] { run(); });
}

void LiveDestination::stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lk(mu_);
    q_.clear();
    st_.state = LiveStatus::Off;
}

void LiveDestination::retryNow() {
    std::lock_guard<std::mutex> lk(mu_);
    kick_ = true;
    cv_.notify_all();
}

void LiveDestination::push(Unit u) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!running_ || st_.state != LiveStatus::Live) return;   // hors liaison : rien ne s'accumule
    if (waitKey_) {
        if (!(u.video && u.key)) return;
        waitKey_ = false;
    }
    // file de plus de 3 s : le réseau ne suit pas ; on vide et on repart sur une image clé
    if (!q_.empty() && u.pts - q_.front().pts > 3 * 90000) {
        st_.dropped += q_.size();
        q_.clear();
        waitKey_ = !(u.video && u.key);
        if (waitKey_) return;
    }
    q_.push_back(std::move(u));
    cv_.notify_one();
}

void LiveDestination::video(const uint8_t* au, size_t n, int64_t pts, bool key) {
    if (!running_) return;
    push(Unit{true, key, pts, std::vector<uint8_t>(au, au + n)});
}
void LiveDestination::audio(const uint8_t* adts, size_t n, int64_t pts) {
    if (!running_) return;
    push(Unit{false, false, pts, std::vector<uint8_t>(adts, adts + n)});
}

bool LiveDestination::pop(Unit& u, int timeoutMs) {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return !q_.empty() || !running_; });
    if (q_.empty()) return false;
    u = std::move(q_.front());
    q_.pop_front();
    return true;
}

void LiveDestination::fail(const std::string& why) {
    std::lock_guard<std::mutex> lk(mu_);
    st_.message = why;
    std::printf("[direct] %s : %s\n", url_.c_str(), why.c_str());
}

void LiveDestination::run() {
    while (running_) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            st_.state = LiveStatus::Connecting;
        }
        const bool isSrt = url_.rfind("srt://", 0) == 0;
        if (isSrt) runSrt(); else runRtmp();
        if (!running_) break;
        std::unique_lock<std::mutex> lk(mu_);
        if (st_.state == LiveStatus::Live || st_.retries == 0) downSince_ = std::chrono::steady_clock::now();
        ++st_.retries;
        st_.state = LiveStatus::Waiting;
        q_.clear();
        const int wait = std::min(30, 2 << std::min(st_.retries - 1, 4));   // 2, 4, 8, 16, 30 s
        retryAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(wait);
        kick_ = false;
        cv_.wait_until(lk, retryAt_, [&] { return !running_ || kick_; });
    }
}

bool LiveDestination::runRtmp() {
    const Url u = parseUrl(url_);
    if (u.host.empty() || (u.scheme != "rtmp" && u.scheme != "rtmps")) { fail("adresse du serveur invalide"); return false; }
    if (key_.empty()) { fail("clé de diffusion manquante"); return false; }
    Conn c;
    std::string err;
    if (!c.open(u.host, u.port, u.scheme == "rtmps", err)) { fail(err); return false; }
    Rtmp r(c);
    const std::string tcUrl = u.scheme + "://" + u.host + ":" + std::to_string(u.port) + "/" + u.app;
    if (!r.connectAndPublish(tcUrl, u.app, key_)) { fail(r.error); return false; }
    r.metadata(1920, 1080, 30, 0);
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_.state = LiveStatus::Live;
        st_.retries = 0;
        st_.message.clear();
        waitKey_ = true;
        liveSince_ = std::chrono::steady_clock::now();
    }
    std::printf("[direct] %s : en direct\n", url_.c_str());
    int64_t base = -1;
    Unit un;
    auto lastPoll = std::chrono::steady_clock::now();
    while (running_) {
        if (pop(un, 200)) {
            if (base < 0) base = un.pts;
            if (un.pts < base) continue;
            const uint32_t ms = uint32_t((un.pts - base) / 90);
            const bool ok = un.video ? r.video(un.data.data(), un.data.size(), ms, un.key) : r.audio(un.data.data(), un.data.size(), ms);
            if (!ok) { fail("connexion coupée par le serveur ou le réseau"); return false; }
            sent_ += un.data.size();
        }
        if (std::chrono::steady_clock::now() - lastPoll > std::chrono::milliseconds(250)) {
            lastPoll = std::chrono::steady_clock::now();
            if (!r.poll()) { fail(r.error.empty() ? "connexion fermée par le serveur" : r.error); return false; }
        }
    }
    return true;
}

bool LiveDestination::runSrt() {
    const Url u = parseUrl(url_);
    if (u.host.empty()) { fail("adresse SRT invalide"); return false; }
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(u.host.c_str(), std::to_string(u.port).c_str(), &hints, &res) != 0 || !res) { fail("adresse introuvable : " + u.host); return false; }
    const SRTSOCKET s = srt_create_socket();
    int live = SRTT_LIVE;
    srt_setsockflag(s, SRTO_TRANSTYPE, &live, sizeof live);
    int lat = std::atoi(queryValue(u.query, "latency").c_str());
    if (lat <= 0) lat = 500;
    srt_setsockflag(s, SRTO_LATENCY, &lat, sizeof lat);
    if (!key_.empty()) srt_setsockflag(s, SRTO_STREAMID, key_.data(), int(key_.size()));
    const std::string pass = queryValue(u.query, "passphrase");
    if (!pass.empty()) srt_setsockflag(s, SRTO_PASSPHRASE, pass.data(), int(pass.size()));
    int to = 5000;
    srt_setsockflag(s, SRTO_CONNTIMEO, &to, sizeof to);
    const int rc = srt_connect(s, res->ai_addr, int(res->ai_addrlen));
    freeaddrinfo(res);
    if (rc == SRT_ERROR) {
        fail(std::string("connexion SRT impossible : ") + srt_getlasterror_str());
        srt_close(s);
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_.state = LiveStatus::Live;
        st_.retries = 0;
        st_.message.clear();
        waitKey_ = true;
        liveSince_ = std::chrono::steady_clock::now();
    }
    std::printf("[direct] %s : en direct\n", url_.c_str());
    bool broken = false;
    std::vector<uint8_t> pkt;
    TsMuxer mux([&](const uint8_t* p, size_t n) {
        pkt.insert(pkt.end(), p, p + n);
        while (pkt.size() >= 1316) {
            if (srt_sendmsg2(s, reinterpret_cast<const char*>(pkt.data()), 1316, nullptr) == SRT_ERROR) broken = true;
            pkt.erase(pkt.begin(), pkt.begin() + 1316);
        }
    }, true);
    auto flush = [&] {
        if (!pkt.empty() && srt_sendmsg2(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), nullptr) == SRT_ERROR) broken = true;
        pkt.clear();
    };
    Unit un;
    auto lastStat = std::chrono::steady_clock::now();
    while (running_ && !broken) {
        if (pop(un, 200)) {
            if (un.video) mux.writeVideo(un.data.data(), un.data.size(), un.pts, un.key);
            else mux.writeAudio(un.data.data(), un.data.size(), un.pts);
            flush();
            sent_ += un.data.size();
        }
        if (std::chrono::steady_clock::now() - lastStat > std::chrono::seconds(1)) {
            lastStat = std::chrono::steady_clock::now();
            SRT_TRACEBSTATS b{};
            if (srt_bstats(s, &b, 1) == 0) {
                rtt_ = b.msRTT;
                retrans_ = b.pktSent > 0 ? 100.0 * double(b.pktRetrans) / double(b.pktSent) : 0.0;
            }
            if (srt_getsockstate(s) != SRTS_CONNECTED) broken = true;
        }
    }
    srt_close(s);
    if (broken && running_) { fail("liaison SRT coupée"); return false; }
    return true;
}

LiveStatus LiveDestination::status() {
    std::lock_guard<std::mutex> lk(mu_);
    const auto now = std::chrono::steady_clock::now();
    const double dt = std::max(0.05, std::chrono::duration<double>(now - lastStat_).count());
    const uint64_t s = sent_;
    st_.mbps = double(s - sentAtStat_) * 8 / dt / 1e6;
    sentAtStat_ = s;
    lastStat_ = now;
    st_.queueMs = q_.size() < 2 ? 0 : double(q_.back().pts - q_.front().pts) / 90.0;
    st_.liveSeconds = st_.state == LiveStatus::Live ? std::chrono::duration<double>(now - liveSince_).count() : 0;
    st_.downSeconds = st_.state != LiveStatus::Live && st_.state != LiveStatus::Off ? std::chrono::duration<double>(now - downSince_).count() : 0;
    st_.retryInS = st_.state == LiveStatus::Waiting ? int(std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::seconds>(retryAt_ - now).count() + 1)) : 0;
    st_.rttMs = rtt_;
    st_.retransPct = retrans_;
    return st_;
}

}  // namespace zu
