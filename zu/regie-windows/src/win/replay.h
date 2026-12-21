// Instant Replay (maquette 11) : relit un extrait du tampon d'une caméra, au ralenti si besoin.
// C'est une source comme une autre : la régie la met à l'antenne avec une transition.
#pragma once
#include <condition_variable>

#include "sources.h"

namespace zu {

class ReplayPlayer : public Source {
public:
    explicit ReplayPlayer(GpuContext& gpu);
    ~ReplayPlayer() override { stop(); }
    void stop() override;

    // Joue aus (qui commencent à une image clé) de inT à outT (heures replayClock()).
    void load(std::vector<ReplayAu> aus, double inT, double outT);
    void restart();                       // reprend au point d'entrée
    std::atomic<float> speed{1.f};        // 1 = temps réel, 0,5 = ralenti
    std::atomic<bool> paused{false};
    std::atomic<bool> loop{true};         // en préparation : l'extrait tourne en boucle
    bool ended() const { return ended_; }
    bool loaded() const { return loaded_; }
    double position() const { return pos_; }   // heure (replayClock) de l'image affichée

private:
    void run();
    std::thread thread_;
    std::mutex cmdMu_;
    std::condition_variable cv_;
    std::vector<ReplayAu> next_;
    double nextIn_ = 0, nextOut_ = 0;
    bool hasNext_ = false;
    std::atomic<bool> restart_{false}, ended_{false}, loaded_{false};
    std::atomic<double> pos_{0};
};

}  // namespace zu
