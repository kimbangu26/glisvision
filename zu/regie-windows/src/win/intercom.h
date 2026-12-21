// Intercom de la régie : micro du PC (maintenir pour parler) et voix des écrans distants dans le casque.
// Bus isolé : rien de ce qui passe ici n'entre dans le mélange PROGRAM, l'enregistrement ou le direct.
// Format unique : PCM 16 bits, 16 kHz, mono (WASAPI partagé convertit vers / depuis la carte son).
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zu {

class Intercom {
public:
    static constexpr int kRate = 16000;
    ~Intercom() { stop(); }

    // Micro de la régie : ouvert seulement pendant qu'on parle.
    void talk(bool on);
    bool talking() const { return talking_; }
    std::function<void(const int16_t*, size_t)> onMic;   // morceaux de 40 ms, appelé depuis le fil du micro

    // Voix reçue (une source = un écran distant) ; mélangée et jouée dans le casque.
    void play(const std::string& src, const int16_t* p, size_t n);
    bool muted = false;

    float micLevel() const { return micLevel_; }     // crête 0..1 du micro (dernier morceau)
    float outLevel() const { return outLevel_; }     // crête 0..1 de ce qui est joué
    const char* micStatus() const { return micStatus_; }
    void stop();

private:
    void micLoop();
    void outLoop();

    std::atomic<bool> talking_{false}, micRun_{false}, outRun_{false};
    std::thread micThread_, outThread_;
    std::atomic<float> micLevel_{0}, outLevel_{0};
    std::atomic<const char*> micStatus_{"micro : prêt"};

    std::mutex mu_;
    std::vector<int32_t> mix_;              // tampon circulaire du mélange
    uint64_t readPos_ = 0;                  // prochain échantillon à jouer
    std::map<std::string, uint64_t> wpos_;  // position d'écriture de chaque source
};

}  // namespace zu
