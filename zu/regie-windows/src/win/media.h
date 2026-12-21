// Médias de la régie : fichiers vidéo (MP4, MOV, MKV, TS… lus en boucle, décodage matériel)
// et images fixes (PNG, JPG, BMP), utilisables comme sources au même titre qu'une caméra.
#pragma once
#include "sources.h"

#include <mfidl.h>
#include <mfreadwrite.h>

#include <string>
#include <thread>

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

// Source « fichier vidéo » : lecture au rythme réel, en boucle, sans copie CPU des images.
class VideoFileSource : public Source {
public:
    VideoFileSource(GpuContext& gpu, std::string label, std::wstring path);
    ~VideoFileSource() override { stop(); }
    bool open();
    void stop() override;
    double durationS() const { return durationS_; }
    double positionS() const { return positionS_; }

private:
    void run();
    std::wstring path_;
    ComPtr<IMFSourceReader> reader_;
    int width_ = 0, height_ = 0;
    double durationS_ = 0;
    std::atomic<double> positionS_{0};
    std::thread thread_;
};

// Vrai si l'extension désigne une image fixe.
bool isPicturePath(const std::wstring& path);

}  // namespace zu
