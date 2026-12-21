// Diffusion en direct (maquette 08) : une seule compression partagée, envoyée à plusieurs destinations.
//
// Chaque destination a son fil, sa file d'attente et ses reconnexions : la panne de l'une n'arrête
// ni les autres ni l'enregistrement. Protocoles : RTMP et RTMPS (YouTube, Facebook… ; TLS par Schannel),
// SRT en appel (serveur privé, autre régie). Vidéo H.264 de l'encodeur PROGRAM, son AAC (ADTS) de la source du son.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zu {

struct LiveStatus {
    enum State { Off, Connecting, Live, Waiting, Error } state = Off;
    std::string message;        // dernière erreur, lisible (« connexion refusée par le serveur »)
    double mbps = 0;            // débit envoyé depuis l'appel précédent
    double rttMs = -1;          // SRT seulement
    double retransPct = -1;     // SRT seulement
    uint64_t dropped = 0;       // unités jetées (file trop longue : réseau trop lent)
    double queueMs = 0;         // retard en file d'attente
    int retries = 0;            // tentatives depuis la dernière coupure
    int retryInS = 0;           // prochaine tentative dans…
    double liveSeconds = 0;     // en direct depuis…
    double downSeconds = 0;     // coupée depuis…
};

class LiveDestination {
public:
    // url : rtmp://hôte[:port]/app, rtmps://hôte[:port]/app ou srt://hôte:port[?latency=ms]
    // key : clé de diffusion (RTMP) ou streamid (SRT, facultatif)
    LiveDestination(std::string url, std::string key);
    ~LiveDestination() { stop(); }
    void start();
    void stop();
    void retryNow();   // « Forcer » : nouvelle tentative tout de suite
    bool running() const { return running_; }

    // Appelés par l'encodeur (vidéo) et le fil principal (son) : jamais bloquants.
    void video(const uint8_t* au, size_t n, int64_t pts90k, bool key);
    void audio(const uint8_t* adts, size_t n, int64_t pts90k);

    LiveStatus status();

private:
    struct Unit { bool video; bool key; int64_t pts; std::vector<uint8_t> data; };
    void push(Unit u);
    bool pop(Unit& u, int timeoutMs);
    void run();
    bool runRtmp();
    bool runSrt();
    void fail(const std::string& why);

    std::string url_, key_;
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Unit> q_;
    bool waitKey_ = true;   // après une saturation : on reprend à la prochaine image clé
    bool kick_ = false;
    LiveStatus st_;
    std::chrono::steady_clock::time_point liveSince_, downSince_, retryAt_, lastStat_;
    std::atomic<uint64_t> sent_{0};
    uint64_t sentAtStat_ = 0;
    std::atomic<double> rtt_{-1}, retrans_{-1};
};

}  // namespace zu
