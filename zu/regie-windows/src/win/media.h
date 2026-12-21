// Médias de la régie : fichiers vidéo (MP4, MOV, MKV, TS… lus en boucle, décodage matériel)
// et images fixes (PNG, JPG, BMP), utilisables comme sources au même titre qu'une caméra.
#pragma once
#include "sources.h"

#include <mfidl.h>
#include <mfreadwrite.h>

#include <string>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

namespace zu {

// Image BGRA en alpha prémultiplié (logo, image plein cadre). Chargée une seule fois en mémoire GPU.
struct Picture {
    ComPtr<ID3D11Texture2D> texture;
    int width = 0, height = 0;
};
bool loadPicture(GpuContext& gpu, const std::wstring& path, Picture& out);
// Vignette : recopie une petite texture BGRA en PNG (seul passage par le CPU, quelques Ko, hors direct).
bool savePicture(GpuContext& gpu, ID3D11Texture2D* bgra, const std::wstring& path);

// Source « image fixe » : publie une seule image.
class ImageSource : public Source {
public:
    ImageSource(GpuContext& gpu, std::string label, const Picture& pic);
    void stop() override {}
};

// Source « fichier vidéo » : lecture au rythme réel, sans copie CPU des images, avec son (PCM pour le mélangeur).
// Commandes du lecteur (maquette 10) : lecture / pause, saut, boucle ou arrêt sur la dernière image.
// Un fichier sans image (MP3, WAV, M4A…) donne une source « son seul » avec une image noire.
class VideoFileSource : public Source {
public:
    VideoFileSource(GpuContext& gpu, std::string label, std::wstring path);
    ~VideoFileSource() override { stop(); }
    bool open();
    void stop() override;
    double durationS() const { return durationS_; }
    double positionS() const;
    bool audioOnly() const { return audioOnly_; }
    bool hasAudio() const { return hasAudio_; }
    const std::wstring& path() const { return path_; }

    void play();
    void pause();
    bool paused() const { return paused_; }
    void seek(double s);
    std::atomic<bool> loop{true};
    bool ended() const { return ended_; }

    // PCM 16 bits entrelacé décodé depuis l'appel précédent
    struct Pcm { std::vector<int16_t> data; int rate = 0, channels = 0; };
    Pcm takePcm();

private:
    void run();
    void runAudio();
    double clockPos() const;
    std::wstring path_;
    ComPtr<IMFSourceReader> reader_, audioReader_;
    int width_ = 0, height_ = 0;
    double durationS_ = 0;
    bool audioOnly_ = false, hasAudio_ = false;
    std::thread thread_, audioThread_;
    // horloge du média : position = basePos_ + (maintenant - baseTime_) en lecture
    mutable std::mutex clockMu_;
    std::chrono::steady_clock::time_point baseTime_;
    double basePos_ = 0;
    std::atomic<bool> paused_{false}, ended_{false};
    std::atomic<int> gen_{0};      // change à chaque saut : les deux fils repositionnent leur lecteur
    std::atomic<double> seekTo_{0};
    std::mutex pcmMu_;
    Pcm pcm_;
    double pcmT0_ = 0;        // instant (s) du premier échantillon en attente dans pcm_
};

// Vrai si l'extension désigne une image fixe.
bool isPicturePath(const std::wstring& path);

}  // namespace zu
