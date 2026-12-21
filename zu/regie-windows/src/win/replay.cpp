#include "replay.h"

#include <chrono>

namespace zu {

ReplayPlayer::ReplayPlayer(GpuContext& gpu) : Source(gpu, "REPLAY") {
    keepReplay = false;
    connected_ = true;
    thread_ = std::thread([this] { run(); });
}

void ReplayPlayer::stop() {
    running_ = false;
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void ReplayPlayer::load(std::vector<ReplayAu> aus, double inT, double outT) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    next_ = std::move(aus);
    nextIn_ = inT;
    nextOut_ = outT;
    hasNext_ = true;
    ended_ = false;
    cv_.notify_all();
}

void ReplayPlayer::restart() {
    ended_ = false;
    restart_ = true;
    cv_.notify_all();
}

void ReplayPlayer::run() {
    using clock = std::chrono::steady_clock;
    std::vector<ReplayAu> clip;
    double inT = 0, outT = 0;
    std::unique_ptr<MfH264Decoder> dec;
    int decW = 0, decH = 0;
    while (running_) {
        {   // attente d'un extrait (ou d'une demande de reprise)
            std::unique_lock<std::mutex> lk(cmdMu_);
            cv_.wait(lk, [&] { return !running_ || hasNext_ || (restart_ && !clip.empty()); });
            if (!running_) break;
            if (hasNext_) { clip = std::move(next_); inT = nextIn_; outT = nextOut_; hasNext_ = false; }
            restart_ = false;
        }
        if (clip.empty()) continue;
        SpsInfo sps;
        if (!findSps(clip[0].data->data(), clip[0].data->size(), sps)) { std::printf("[replay] extrait sans SPS\n"); clip.clear(); continue; }
        if (!dec || sps.width != decW || sps.height != decH) {
            auto d = std::make_unique<MfH264Decoder>();
            if (!d->init(gpu_, sps.width, sps.height)) { std::printf("[replay] décodeur indisponible\n"); clip.clear(); continue; }
            dec = std::move(d);
            decW = sps.width;
            decH = sps.height;
        }
        loaded_ = true;
        bool again = true;
        while (again && running_) {
            again = false;
            ended_ = false;
            auto due = clock::now();
            int64_t prevPts = -1;
            bool interrupted = false;
            for (size_t i = 0; i < clip.size() && running_; ++i) {
                const ReplayAu& a = clip[i];
                if (a.t > outT) break;
                const bool show = a.t >= inT;
                if (show) {
                    if (prevPts >= 0) {
                        const int64_t d = std::clamp<int64_t>(a.pts - prevPts, 0, 90000);
                        due += std::chrono::microseconds(int64_t(double(d) * 100.0 / 9.0 / std::max(0.05f, speed.load())));
                    }
                    prevPts = a.pts;
                    std::unique_lock<std::mutex> lk(cmdMu_);
                    // pause : on attend sans avancer l'horloge de l'extrait
                    while (running_ && paused && !hasNext_ && !restart_) { cv_.wait_for(lk, std::chrono::milliseconds(20)); due = clock::now(); }
                    cv_.wait_until(lk, due, [&] { return !running_ || hasNext_ || restart_.load(); });
                    if (!running_ || hasNext_ || restart_) { interrupted = true; break; }
                    if (clock::now() > due + std::chrono::milliseconds(200)) due = clock::now();
                }
                dec->decode(a.data->data(), a.data->size(), a.pts, [&](FramePtr f) {
                    if (show) { publish(std::move(f)); pos_ = a.t; }
                });
            }
            if (interrupted) break;
            ended_ = true;
            // fin de l'extrait : on garde la dernière image ; en boucle, on reprend après une courte pause
            std::unique_lock<std::mutex> lk(cmdMu_);
            if (loop) {
                cv_.wait_for(lk, std::chrono::milliseconds(600), [&] { return !running_ || hasNext_ || restart_.load(); });
                if (running_ && !hasNext_ && loop) { again = true; restart_ = false; }
            }
        }
        if (restart_ || hasNext_) continue;
        // attente d'une nouvelle commande ; la reprise rejoue le même extrait
    }
}

}  // namespace zu
