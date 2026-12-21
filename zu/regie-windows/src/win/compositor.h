// Compositeur du spike : tout passe par le processeur vidéo D3D11 (conversion de couleur
// et mise à l'échelle matérielles), sans aucune relecture vers la mémoire CPU.
//   NV12 décodé  --blit-->  région d'une surface BGRA (PROGRAM plein cadre, MULTIVIEW en mosaïque)
//   BGRA PROGRAM --blit-->  NV12 (entrée de l'encodeur matériel)
#pragma once
#include <map>
#include <tuple>

#include "gpu.h"
#include "mf_decoder.h"

#include <d3d11_1.h>   // après gpu.h (ordre winsock2.h / windows.h)

namespace zu {

class Compositor {
public:
    bool init(GpuContext& gpu, int width, int height);

    ID3D11Texture2D* program() const { return pgm_.Get(); }
    ID3D11Texture2D* multiview() const { return mv_.Get(); }

    // Efface une surface BGRA (fond noir) ; utilise une vue de rendu, pas de copie CPU.
    void clear(ID3D11Texture2D* bgra, float r = 0.f, float g = 0.f, float b = 0.f);
    // Dessine une image décodée dans le rectangle dst d'une surface BGRA, en respectant le rapport d'aspect.
    bool blit(const DecodedFrame& f, ID3D11Texture2D* dstBgra, RECT dst);
    // Rectangle réellement occupé par une image fw x fh dessinée dans dst (rapport d'aspect conservé, centrée).
    static RECT fitRect(int fw, int fh, RECT dst);
    // Cadre de couleur d'épaisseur t tracé à l'extérieur de r (ClearView D3D11.1, sans copie CPU).
    // Sans contexte D3D11.1, ne fait rien.
    void outline(ID3D11Texture2D* bgra, RECT r, int t, float red, float green, float blue);
    // Convertit PROGRAM (BGRA) en NV12 pour l'encodeur.
    bool toNv12(ID3D11Texture2D* srcBgra, ID3D11Texture2D* dstNv12);

    // Crée une texture NV12 utilisable comme sortie du processeur vidéo et entrée d'encodeur.
    ComPtr<ID3D11Texture2D> createNv12() const;
    // Surface BGRA de travail à la taille PROGRAM (rendu cible + lecture par shader).
    ComPtr<ID3D11Texture2D> createBgra() const;

    int width() const { return w_; }
    int height() const { return h_; }

    // Mesure GPU du temps de composition (requêtes d'horodatage, lues avec retard pour ne pas bloquer).
    void gpuTimerBegin();
    void gpuTimerEnd();
    double lastGpuMs() const { return lastGpuMs_; }

private:
    struct Vp {
        ComPtr<ID3D11VideoProcessorEnumerator> en;
        ComPtr<ID3D11VideoProcessor> vp;
    };
    Vp* processor(int inW, int inH, bool rgbInput);
    ID3D11VideoProcessorOutputView* outputView(Vp& vp, ID3D11Texture2D* tex);

    ID3D11RenderTargetView* rtv(ID3D11Texture2D* bgra);

    GpuContext* gpu_ = nullptr;
    ComPtr<ID3D11DeviceContext1> ctx1_;   // pour ClearView (cadre du PROGRAM dans MULTIVIEW)
    int w_ = 0, h_ = 0;
    ComPtr<ID3D11Texture2D> pgm_, mv_;
    std::map<std::tuple<int, int, bool>, Vp> vps_;
    std::map<std::pair<ID3D11VideoProcessorEnumerator*, ID3D11Texture2D*>, ComPtr<ID3D11VideoProcessorOutputView>> outViews_;
    std::map<ID3D11Texture2D*, ComPtr<ID3D11RenderTargetView>> rtvs_;

    static constexpr int kQ = 4;
    ComPtr<ID3D11Query> qDisjoint_[kQ], qBegin_[kQ], qEnd_[kQ];
    int qIndex_ = 0;
    int qIssued_ = 0;
    double lastGpuMs_ = 0;
};

}  // namespace zu
