#include "sources.h"

#include <cstring>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstdlib>
#include <fstream>

#include <srt.h>

namespace zu {

namespace {
int64_t nowTick() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}  // namespace

// ================================================================ Source

void Source::feedTs(const uint8_t* p, size_t n) {
    bytes_ += n;
    if (!demux_) {
        demux_ = std::make_unique<TsDemuxer>([this](EsFrame&& f) {
            if (f.streamType == 0x1B) decodeAu(f.data.data(), f.data.size(), f.pts);
            else if (f.streamType == 0x0F && f.pts >= 0) {   // AAC ADTS : pris par la régie si la caméra est à l'antenne
                std::lock_guard<std::mutex> lk(audioMu_);
                if (audio_.size() >= 100) audio_.erase(audio_.begin());
                audio_.push_back({std::move(f.data), f.pts});
            }
        });
    }
    demux_->push(p, n);
}

double Source::replayClock() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::vector<Source::ReplayAu> Source::replayCopy(double t0, double t1) {
    std::lock_guard<std::mutex> lk(replayMu_);
    std::vector<ReplayAu> out;
    if (replay_.empty()) return out;
    // départ : dernière image clé avec SPS à ou avant t0, sinon la première après
    size_t start = replay_.size();
    for (size_t i = 0; i < replay_.size(); ++i) {
        const ReplayAu& a = replay_[i];
        if (!a.key) continue;
        SpsInfo s;
        if (!findSps(a.data->data(), a.data->size(), s)) continue;
        if (a.t <= t0 || start == replay_.size()) start = i;
        if (a.t > t0) break;
    }
    for (size_t i = start; i < replay_.size() && replay_[i].t <= t1; ++i) out.push_back(replay_[i]);
    return out;
}

double Source::replayOldest() {
    std::lock_guard<std::mutex> lk(replayMu_);
    return replay_.empty() ? 0 : replay_.front().t;
}

void Source::decodeAu(const uint8_t* au, size_t n, int64_t pts90k) {
    if (keepReplay) {
        ReplayAu r;
        r.data = std::make_shared<const std::vector<uint8_t>>(au, au + n);
        r.pts = pts90k;
        r.t = replayClock();
        r.key = isKeyFrame(au, n);
        std::lock_guard<std::mutex> lk(replayMu_);
        replay_.push_back(std::move(r));
        while (!replay_.empty() && replay_.front().t < replay_.back().t - kReplaySeconds) replay_.pop_front();
    }
    if (decoderFailed_) return;
    if (!decoder_) {
        // On attend une image clé portant le SPS pour connaître la taille.
        if (!isKeyFrame(au, n) || !findSps(au, n, sps_)) return;
        auto d = std::make_unique<MfH264Decoder>();
        if (!d->init(gpu_, sps_.width, sps_.height)) {
            std::fprintf(stderr, "[%s] initialisation du décodeur impossible\n", label_.c_str());
            decoderFailed_ = true;
            return;
        }
        std::printf("[%s] décodeur matériel prêt : %dx%d (profil %d, niveau %d)\n", label_.c_str(), sps_.width, sps_.height,
                    sps_.profileIdc, sps_.levelIdc);
        decoder_ = std::move(d);
    }
    noteArrival(pts90k);
    const int64_t t0 = nowTick();
    const bool ok = decoder_->decode(au, n, pts90k, [this](FramePtr f) {
        ++frames_;
        std::lock_guard<std::mutex> lk(mu_);
        latest_ = std::move(f);
    });
    decodeMsAcc_ = decodeMsAcc_ + double(nowTick() - t0) / 1000.0;
    if (!ok) ++errors_;
}

void Source::noteArrival(int64_t pts90k) {
    if (pts90k < 0) return;
    const int64_t now = nowTick();
    std::lock_guard<std::mutex> lk(mu_);
    // Saut de PTS de plus de 10 s (reconnexion, rebouclage 33 bits) : nouvelle référence.
    if (lastPts90k_ >= 0 && std::llabs(pts90k - lastPts90k_) > 10 * 90000) lagBaseUs_ = INT64_MAX;
    lastPts90k_ = pts90k;
    const int64_t off = now - pts90k * 100 / 9;   // µs, à une constante près (horloges différentes)
    if (off < lagBaseUs_) lagBaseUs_ = off;
    const double lag = double(off - lagBaseUs_) / 1000.0;
    lagSumMs_ += lag;
    ++lagCount_;
    if (lag > lagMaxMs_) lagMaxMs_ = lag;
}

SourceStats Source::snapshot() {
    SourceStats s;
    const int64_t now = nowTick();
    const double dt = lastSnapshotTick_ ? double(now - lastSnapshotTick_) / 1e6 : 1.0;
    lastSnapshotTick_ = now;
    const uint64_t f = frames_, b = bytes_;
    const double acc = decodeMsAcc_;
    s.decodeFps = double(f - lastFrames_) / dt;
    s.inputMbps = double(b - lastBytes_) * 8.0 / dt / 1e6;
    s.avgDecodeMs = f > lastFrames_ ? (acc - lastDecodeMsAcc_) / double(f - lastFrames_) : 0;
    lastFrames_ = f;
    lastBytes_ = b;
    lastDecodeMsAcc_ = acc;
    s.framesDecoded = f;
    s.decodeErrors = errors_;
    if (demux_) { s.ccErrors = demux_->stats().ccErrors; s.droppedPes = demux_->stats().droppedPes; }
    s.width = sps_.width;
    s.height = sps_.height;
    s.connected = connected_;
    s.transport = transportStats();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (lagCount_) {
            s.arrivalLagMs = lagSumMs_ / double(lagCount_);
            s.arrivalLagMaxMs = lagMaxMs_;
        }
        lagSumMs_ = 0;
        lagMaxMs_ = -1;
        lagCount_ = 0;
    }
    return s;
}

// ================================================================ FileSource

std::shared_ptr<const std::vector<FileSource::Au>> FileSource::load(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { std::fprintf(stderr, "[fichier] impossible d'ouvrir %s\n", path.c_str()); return nullptr; }
    std::vector<uint8_t> ts((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto aus = std::make_shared<std::vector<Au>>();
    TsDemuxer dm([&](EsFrame&& f) {
        if (f.streamType == 0x1B) aus->push_back({std::move(f.data), f.pts});
    });
    dm.push(ts.data(), ts.size());
    dm.flush();
    if (aus->empty()) { std::fprintf(stderr, "[fichier] aucune vidéo H.264 dans %s\n", path.c_str()); return nullptr; }
    std::printf("[fichier] %s : %zu images H.264\n", path.c_str(), aus->size());
    return aus;
}

FileSource::FileSource(GpuContext& gpu, std::string label, std::shared_ptr<const std::vector<Au>> aus)
    : Source(gpu, std::move(label)), aus_(std::move(aus)) {
    connected_ = true;
    thread_ = std::thread([this] { run(); });
}

void FileSource::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void FileSource::run() {
    const auto& aus = *aus_;
    const int64_t first = aus.front().pts;
    const int64_t span = aus.back().pts - first + 3000;   // durée d'une boucle (90 kHz)
    const auto start = std::chrono::steady_clock::now();
    int64_t loopOffset = 0;
    size_t i = 0;
    while (running_) {
        const int64_t pts = aus[i].pts - first + loopOffset;
        const auto due = start + std::chrono::microseconds(pts * 100 / 9);
        std::this_thread::sleep_until(due);
        decodeAu(aus[i].data.data(), aus[i].data.size(), pts);
        if (++i == aus.size()) { i = 0; loopOffset += span; }
    }
}

// ================================================================ SRT

SrtSource::SrtSource(GpuContext& gpu, std::string label, int socket) : Source(gpu, std::move(label)), sock_(socket) {
    connected_ = true;
    thread_ = std::thread([this] { run(); });
}

void SrtSource::stop() {
    running_ = false;
    srt_close(sock_);
    if (thread_.joinable()) thread_.join();
}

void SrtSource::run() {
    char buf[1500];
    while (running_) {
        const int n = srt_recvmsg(sock_, buf, sizeof buf);
        if (n <= 0) {
            if (running_) std::printf("[%s] déconnecté : %s\n", label_.c_str(), srt_getlasterror_str());
            break;
        }
        if (n > 5 && std::memcmp(buf, "ZUA", 3) == 0) {   // intercom : voix du cadreur (bus isolé, jamais dans PROGRAM)
            const size_t off = 5 + size_t(uint8_t(buf[4]));
            if (size_t(n) > off) {
                std::vector<int16_t> pcm((size_t(n) - off) / 2);
                std::memcpy(pcm.data(), buf + off, pcm.size() * 2);
                std::lock_guard<std::mutex> lk(statusMu_);
                talk_.push_back(std::move(pcm));
                if (talk_.size() > 200) talk_.erase(talk_.begin());
            }
            continue;
        }
        if (n > 3 && std::memcmp(buf, "ZU ", 3) == 0) {   // état envoyé par la caméra (batterie, Wi-Fi…), pas de la vidéo
            std::lock_guard<std::mutex> lk(statusMu_);
            status_.assign(buf, size_t(n));
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(isoMu_);
            if (iso_) { std::fwrite(buf, 1, size_t(n), iso_); isoBytes_ += uint64_t(n); }
        }
        feedTs(reinterpret_cast<const uint8_t*>(buf), size_t(n));
    }
    connected_ = false;   // la dernière image reste affichée (gel) ; le compositeur l'indique
}

std::string SrtSource::transportStats() {
    if (!connected_) return "déconnecté";
    SRT_TRACEBSTATS st{};
    if (srt_bstats(sock_, &st, 1) != 0) return {};
    char line[200];
    // tampon SRT : durée de vidéo retenue côté réception (≈ latence SRT en régime normal)
    std::snprintf(line, sizeof line, "RTT %.1f ms, perdus %d, jetés %d, %.2f Mb/s, tampon SRT %d ms", st.msRTT, st.pktRcvLoss,
                  st.pktRcvDrop, st.mbpsRecvRate, st.msRcvBuf);
    return line;
}

bool SrtListener::start(GpuContext& gpu, int port, int latencyMs, OnSource onSource) {
    gpu_ = &gpu;
    port_ = port;
    onSource_ = std::move(onSource);
    listener_ = srt_create_socket();
    if (listener_ == SRT_INVALID_SOCK) { std::fprintf(stderr, "[srt] %s\n", srt_getlasterror_str()); return false; }
    int live = SRTT_LIVE;
    srt_setsockflag(listener_, SRTO_TRANSTYPE, &live, sizeof live);
    srt_setsockflag(listener_, SRTO_RCVLATENCY, &latencyMs, sizeof latencyMs);
    // Correcteur de dérive d'horloge SRT désactivé : sur Wi-Fi (téléphone Galaxy A05, 21/12/2026), il a décalé
    // l'heure de livraison de +160 à +450 ms d'un coup, sans jamais revenir (tampon de réception 237 -> 400 ms).
    // Sans lui, la dérive réelle entre les horloges téléphone et PC (quelques ppm) ne représente que quelques dizaines de ms par heure au pire.
    bool driftTracer = false;
    srt_setsockflag(listener_, SRTO_DRIFTTRACER, &driftTracer, sizeof driftTracer);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(uint16_t(port));
    sa.sin_addr.s_addr = INADDR_ANY;
    if (srt_bind(listener_, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == SRT_ERROR ||
        srt_listen(listener_, 16) == SRT_ERROR) {
        std::fprintf(stderr, "[srt] écoute sur le port %d impossible : %s\n", port, srt_getlasterror_str());
        srt_close(listener_);
        listener_ = -1;
        return false;
    }
    std::printf("[srt] en écoute sur UDP %d (latence %d ms)\n", port, latencyMs);
    running_ = true;
    thread_ = std::thread([this] { run(); });
    return true;
}

void SrtListener::run() {
    while (running_) {
        sockaddr_storage peer{};
        int len = sizeof peer;
        const SRTSOCKET c = srt_accept(listener_, reinterpret_cast<sockaddr*>(&peer), &len);
        if (c == SRT_INVALID_SOCK) {
            if (running_) std::fprintf(stderr, "[srt] accept : %s\n", srt_getlasterror_str());
            break;
        }
        char sid[512] = {};
        int sidLen = sizeof sid - 1;
        srt_getsockflag(c, SRTO_STREAMID, sid, &sidLen);
        char ip[64] = "?";
        if (peer.ss_family == AF_INET)
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&peer)->sin_addr, ip, sizeof ip);
        // streamid attendu : "#!::r=zu/<camera>/<flux>,m=publish" (format SRT Access Control)
        std::string id(sid, size_t(std::max(0, sidLen)));
        std::string label = id;
        if (const auto r = id.find("r="); r != std::string::npos) {
            const auto end = id.find(',', r);
            label = id.substr(r + 2, end == std::string::npos ? std::string::npos : end - (r + 2));
        }
        if (label.empty()) label = "srt:" + std::to_string(port_);
        label += std::string(" @") + ip;
        std::printf("[srt] connexion acceptée : %s (streamid \"%s\")\n", label.c_str(), id.c_str());
        auto src = std::make_unique<SrtSource>(*gpu_, label, c);
        if (label.find("/proxy") != std::string::npos) src->keepReplay = false;
        src->streamId = id;
        onSource_(std::move(src));
    }
}

void SrtListener::stop() {
    if (!running_.exchange(false)) return;
    srt_close(listener_);
    if (thread_.joinable()) thread_.join();
}

}  // namespace zu

namespace zu {
// SRT est bidirectionnel : la régie répond sur la connexion de la caméra (tally), sans second port.
bool SrtSource::sendControl(const std::string& msg) {
    if (!connected_ || !running_) return false;
    return srt_sendmsg2(sock_, msg.data(), int(msg.size()), nullptr) != SRT_ERROR;
}
}  // namespace zu

namespace zu {
size_t Source::replayBytes() {
    std::lock_guard<std::mutex> lk(replayMu_);
    size_t b = 0;
    for (auto& a : replay_) b += a.data->size();
    return b;
}
}  // namespace zu
