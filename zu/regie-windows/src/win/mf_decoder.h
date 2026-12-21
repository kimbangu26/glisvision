// Décodeur H.264 matériel via la MFT Microsoft en mode D3D11 (DXVA) :
// la sortie est une texture NV12 du GPU, jamais recopiée en mémoire CPU.
#pragma once
#include <mftransform.h>

#include <functional>
#include <memory>

#include "gpu.h"

namespace zu {

struct DecodedFrame {
    ComPtr<IMFSample> sample;          // maintient la surface du décodeur en vie tant qu'on l'utilise
    ComPtr<ID3D11Texture2D> texture;   // souvent un tableau de textures (pool du décodeur)
    UINT subresource = 0;              // tranche du tableau
    int width = 0, height = 0;         // dimensions utiles (après recadrage)
    int64_t pts90k = 0;
    bool rgb = false;                  // BGRA (image fixe) au lieu de NV12
};
using FramePtr = std::shared_ptr<DecodedFrame>;

class MfH264Decoder {
public:
    bool init(GpuContext& gpu, int width, int height);
    // Soumet une unité d'accès Annex B ; onFrame est appelé pour chaque image sortie.
    bool decode(const uint8_t* au, size_t len, int64_t pts90k, const std::function<void(FramePtr)>& onFrame);
    bool hardwareAccelerated() const { return d3dAware_; }

private:
    bool setOutputNv12();
    bool drain(const std::function<void(FramePtr)>& onFrame);

    ComPtr<IMFTransform> mft_;
    int width_ = 0, height_ = 0;
    bool d3dAware_ = false;
    bool providesSamples_ = false;
};

}  // namespace zu
