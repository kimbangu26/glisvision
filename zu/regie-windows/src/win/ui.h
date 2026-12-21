// Habillage de l'interface (texte, panneaux, boutons) dessiné par Direct2D directement sur une surface du GPU.
// Les images vidéo ne passent jamais par ici : elles sont posées par le processeur vidéo (compositor) ou par Quad.
#pragma once
#include <map>
#include <d2d1_1.h>
#include <dwrite.h>

#include <string>

#include "gpu.h"

namespace zu {

struct Color { float r, g, b, a = 1.f; };

namespace colors {
constexpr Color bg{0.035f, 0.04f, 0.055f};
constexpr Color panel{0.085f, 0.095f, 0.125f};
constexpr Color panelHi{0.16f, 0.17f, 0.20f};
constexpr Color text{0.92f, 0.93f, 0.95f};
constexpr Color dim{0.60f, 0.63f, 0.68f};
constexpr Color red{0.88f, 0.13f, 0.13f};
constexpr Color green{0.15f, 0.70f, 0.30f};
constexpr Color amber{0.95f, 0.65f, 0.10f};
constexpr Color black{0.f, 0.f, 0.f};
}  // namespace colors

// Small 18, Normal 24 demi-gras, Large 32 gras, Title 44 gras, Label 15 gras (titres de section), Body 21,
// Mono 19 et MonoBig 30 (compteurs, chiffres), Button 21 gras, Huge 60 gras (titres incrustés), Sub 40 (fonction incrustée).
enum class Font { Small, Normal, Large, Title, Label, Body, Mono, MonoBig, Button, Huge, Sub, Count };
enum class Align { Left, Center, Right };

class Ui {
public:
    bool init(GpuContext& gpu, ID3D11Texture2D* target);
    void begin();
    void clear(Color c);   // entre begin() et end() ; {0,0,0,0} : transparent
    void end();

    void fill(D2D1_RECT_F r, Color c, float radius = 0);
    void frame(D2D1_RECT_F r, Color c, float width, float radius = 0);
    void line(D2D1_RECT_F r, Color c, float width);   // segment (left,top) -> (right,bottom)
    void text(const std::wstring& s, D2D1_RECT_F r, Font f, Color c, Align a = Align::Left);
    void dot(float x, float y, float radius, Color c);
    float measure(const std::wstring& s, Font f);   // largeur du texte en pixels
    void textBlock(const std::wstring& s, D2D1_RECT_F r, Font f, Color c);   // texte sur plusieurs lignes, en haut à gauche
    // Texte d'une taille libre (titres incrustés réglables) ; formats gardés en cache par taille.
    void textSized(const std::wstring& s, D2D1_RECT_F r, float size, bool bold, Color c, Align a = Align::Left);
    float measureSized(const std::wstring& s, float size, bool bold);

private:
    IDWriteTextFormat* format(Font f);
    ID2D1SolidColorBrush* brush(Color c);

    ComPtr<ID2D1Factory1> factory_;
    ComPtr<ID2D1RenderTarget> rt_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<IDWriteTextFormat> fonts_[int(Font::Count)];
    ComPtr<IDWriteInlineObject> trimSigns_[int(Font::Count)];
    IDWriteTextFormat* sized(float size, bool bold);
    std::map<int, ComPtr<IDWriteTextFormat>> sized_;
};

// Dessine une texture BGRA (avec opacité) dans un rectangle d'une autre texture BGRA, par un petit shader.
// Sert au fondu PROGRAM et à l'aperçu PROGRAM dans l'interface : copie GPU -> GPU uniquement.
class Quad {
public:
    bool init(GpuContext& gpu);
    // u0..v1 : partie de la source à copier (coordonnées 0..1), pour les volets et rognages.
    void draw(ID3D11Texture2D* src, ID3D11Texture2D* dst, RECT dstRect, float alpha, float u0 = 0, float v0 = 0, float u1 = 1, float v1 = 1);

private:
    ID3D11ShaderResourceView* srv(ID3D11Texture2D* t);
    ID3D11RenderTargetView* rtv(ID3D11Texture2D* t);

    GpuContext* gpu_ = nullptr;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11Buffer> cb_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11BlendState> blend_;
    ComPtr<ID3D11RasterizerState> raster_;
    std::vector<std::pair<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>>> srvs_;
    std::vector<std::pair<ID3D11Texture2D*, ComPtr<ID3D11RenderTargetView>>> rtvs_;
};

}  // namespace zu
