// Écoute de la caméra à l'antenne : AAC (ADTS) -> décodeur Media Foundation -> haut-parleurs (WASAPI partagé).
// Appelé depuis le fil principal de la régie, environ 30 fois par seconde. Tout échec est non bloquant :
// sans carte son ou sans décodeur AAC, la régie continue sans écoute.
#pragma once
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace zu {

using Microsoft::WRL::ComPtr;

class AudioMonitor {
public:
    ~AudioMonitor() { stop(); }
    // Une ou plusieurs trames ADTS. Le format (fréquence, canaux) est lu dans l'en-tête ADTS.
    void push(const uint8_t* adts, size_t n);
    // Changement de caméra : on vide le décodeur (le flux suivant peut avoir un autre format).
    void reset();
    void stop();
    bool muted = false;
    bool playback = true;   // false : décodage seul, pour le vumètre (aucune sortie audio ouverte)
    std::function<void(const int16_t*, size_t frames, int rate, int channels)> onPcm;   // PCM décodé (mélangeur)
    // Crête (0..1) des échantillons décodés depuis le dernier appel ; -1 si rien n'a été décodé.
    float takePeak() { const float p = peak_; peak_ = -1; return p; }
    const std::string& status() const { return status_; }

private:
    bool open(int sampleRate, int channels);
    void decodeFrame(const uint8_t* f, size_t n);
    void play(const uint8_t* pcm, size_t bytes);

    ComPtr<IMFTransform> dec_;
    ComPtr<IAudioClient> client_;
    ComPtr<IAudioRenderClient> render_;
    UINT32 bufferFrames_ = 0;
    int rate_ = 0, channels_ = 0;
    bool failed_ = false, primed_ = false;
    int64_t sampleTime_ = 0;
    float peak_ = -1;
    std::string status_ = "écoute : en attente d'audio";
};

}  // namespace zu
