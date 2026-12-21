#include "ui.h"

#include <d3dcompiler.h>

namespace zu {

// ================================================================ Ui (Direct2D + DirectWrite)

bool Ui::init(GpuContext& gpu, ID3D11Texture2D* target) {
    (void)gpu;
    D2D1_FACTORY_OPTIONS fo{};
    ZU_TRY(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo,
                             reinterpret_cast<void**>(factory_.GetAddressOf())));
    ComPtr<IDXGISurface> surface;
    ZU_TRY(target->QueryInterface(IID_PPV_ARGS(&surface)));
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_HARDWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    ZU_TRY(factory_->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, &rt_));
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    ZU_TRY(rt_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_));
    ZU_TRY(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                               reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())));
    const struct { const wchar_t* face; float size; DWRITE_FONT_WEIGHT w; } spec[int(Font::Count)] = {
        {L"Segoe UI", 18.f, DWRITE_FONT_WEIGHT_NORMAL},   {L"Segoe UI", 24.f, DWRITE_FONT_WEIGHT_SEMI_BOLD},
        {L"Segoe UI", 32.f, DWRITE_FONT_WEIGHT_BOLD},     {L"Segoe UI", 44.f, DWRITE_FONT_WEIGHT_BOLD},
        {L"Segoe UI", 15.f, DWRITE_FONT_WEIGHT_BOLD},     {L"Segoe UI", 21.f, DWRITE_FONT_WEIGHT_NORMAL},
        {L"Consolas", 19.f, DWRITE_FONT_WEIGHT_BOLD},     {L"Consolas", 30.f, DWRITE_FONT_WEIGHT_BOLD},
        {L"Segoe UI", 21.f, DWRITE_FONT_WEIGHT_BOLD},     {L"Segoe UI", 80.f, DWRITE_FONT_WEIGHT_BOLD},
        {L"Segoe UI", 50.f, DWRITE_FONT_WEIGHT_NORMAL}};
    for (int i = 0; i < int(Font::Count); ++i) {
        ZU_TRY(dwrite_->CreateTextFormat(spec[i].face, nullptr, spec[i].w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                         spec[i].size, L"fr-FR", &fonts_[i]));
        fonts_[i]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fonts_[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        // Texte trop long : coupé avec « … » plutôt que tronqué net
        ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dwrite_->CreateEllipsisTrimmingSign(fonts_[i].Get(), &ellipsis))) {
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            fonts_[i]->SetTrimming(&tr, ellipsis.Get());
            trimSigns_[i] = ellipsis;
        }
    }
    return true;
}

void Ui::begin() { rt_->BeginDraw(); }
void Ui::clear(Color c) { rt_->Clear(D2D1::ColorF(c.r, c.g, c.b, c.a)); }

void Ui::end() {
    const HRESULT hr = rt_->EndDraw();
    if (FAILED(hr)) hrOk(hr, "ID2D1RenderTarget::EndDraw");
}

ID2D1SolidColorBrush* Ui::brush(Color c) {
    brush_->SetColor(D2D1::ColorF(c.r, c.g, c.b, c.a));
    return brush_.Get();
}

IDWriteTextFormat* Ui::format(Font f) { return fonts_[int(f)].Get(); }

void Ui::fill(D2D1_RECT_F r, Color c, float radius) {
    if (radius > 0) rt_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush(c));
    else rt_->FillRectangle(r, brush(c));
}

void Ui::frame(D2D1_RECT_F r, Color c, float width, float radius) {
    if (radius > 0) rt_->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush(c), width);
    else rt_->DrawRectangle(r, brush(c), width);
}

void Ui::line(D2D1_RECT_F r, Color c, float width) { rt_->DrawLine(D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.bottom), brush(c), width); }

void Ui::text(const std::wstring& s, D2D1_RECT_F r, Font f, Color c, Align a) {
    auto* fmt = format(f);
    fmt->SetTextAlignment(a == Align::Left ? DWRITE_TEXT_ALIGNMENT_LEADING
                          : a == Align::Center ? DWRITE_TEXT_ALIGNMENT_CENTER
                                               : DWRITE_TEXT_ALIGNMENT_TRAILING);
    rt_->DrawText(s.c_str(), UINT32(s.size()), fmt, r, brush(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Ui::dot(float x, float y, float radius, Color c) {
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), radius, radius), brush(c));
}

void Ui::textBlock(const std::wstring& s, D2D1_RECT_F r, Font f, Color c) {
    auto* fmt = format(f);
    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    rt_->DrawText(s.c_str(), UINT32(s.size()), fmt, r, brush(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

IDWriteTextFormat* Ui::sized(float size, bool bold) {
    const int key = int(size * 2) * 2 + (bold ? 1 : 0);
    auto& f = sized_[key];
    if (!f) {
        if (FAILED(dwrite_->CreateTextFormat(L"Segoe UI", nullptr, bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, size, L"fr-FR", &f))) return format(Font::Huge);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return f.Get();
}
void Ui::textSized(const std::wstring& s, D2D1_RECT_F r, float size, bool bold, Color c, Align a) {
    auto* fmt = sized(size, bold);
    fmt->SetTextAlignment(a == Align::Left ? DWRITE_TEXT_ALIGNMENT_LEADING : a == Align::Center ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_TRAILING);
    rt_->DrawText(s.c_str(), UINT32(s.size()), fmt, r, brush(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}
float Ui::measureSized(const std::wstring& s, float size, bool bold) {
    ComPtr<IDWriteTextLayout> l;
    if (FAILED(dwrite_->CreateTextLayout(s.c_str(), UINT32(s.size()), sized(size, bold), 100000.f, 400.f, &l))) return 0;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}
float Ui::measure(const std::wstring& s, Font f) {
    ComPtr<IDWriteTextLayout> l;
    if (FAILED(dwrite_->CreateTextLayout(s.c_str(), UINT32(s.size()), format(f), 10000.f, 200.f, &l))) return 0;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}

// ================================================================ Quad (shader de recopie avec opacité)

namespace {
const char kShader[] = R"(
cbuffer P : register(b0) { float4 alpha; float4 uvr; };
Texture2D tex : register(t0);
SamplerState smp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    V o;
    float2 uv = float2(id & 1, id >> 1);
    o.uv = lerp(uvr.xy, uvr.zw, uv);
    o.pos = float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
    return o;
}
float4 ps(V i) : SV_Target { return tex.Sample(smp, i.uv) * alpha.x; }   // alpha prémultiplié
)";

using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                      ID3DBlob**, ID3DBlob**);

bool compile(const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
    // d3dcompiler_47.dll fait partie de Windows 10 et 11 : chargée à la demande, aucune dépendance de compilation.
    static HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!dll) { std::fprintf(stderr, "[quad] d3dcompiler_47.dll introuvable\n"); return false; }
    auto fn = reinterpret_cast<D3DCompileFn>(reinterpret_cast<void*>(GetProcAddress(dll, "D3DCompile")));
    if (!fn) return false;
    ComPtr<ID3DBlob> err;
    const HRESULT hr = fn(kShader, sizeof kShader - 1, "quad", nullptr, nullptr, entry, target, 0, 0, &out, &err);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[quad] compilation %s : %s\n", entry, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return false;
    }
    return true;
}
}  // namespace

bool Quad::init(GpuContext& gpu) {
    gpu_ = &gpu;
    ComPtr<ID3DBlob> vsb, psb;
    if (!compile("vs", "vs_4_0", vsb) || !compile("ps", "ps_4_0", psb)) return false;
    ZU_TRY(gpu.device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs_));
    ZU_TRY(gpu.device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps_));
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 32;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ZU_TRY(gpu.device->CreateBuffer(&bd, nullptr, &cb_));
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ZU_TRY(gpu.device->CreateSamplerState(&sd, &sampler_));
    D3D11_BLEND_DESC bl{};
    auto& t = bl.RenderTarget[0];
    t.BlendEnable = TRUE;
    t.SrcBlend = D3D11_BLEND_ONE;
    t.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    t.BlendOp = D3D11_BLEND_OP_ADD;
    t.SrcBlendAlpha = D3D11_BLEND_ONE;
    t.DestBlendAlpha = D3D11_BLEND_ZERO;
    t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ZU_TRY(gpu.device->CreateBlendState(&bl, &blend_));
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    ZU_TRY(gpu.device->CreateRasterizerState(&rd, &raster_));
    return true;
}

ID3D11ShaderResourceView* Quad::srv(ID3D11Texture2D* t) {
    for (auto& p : srvs_) if (p.first == t) return p.second.Get();
    ComPtr<ID3D11ShaderResourceView> v;
    if (FAILED(gpu_->device->CreateShaderResourceView(t, nullptr, &v))) return nullptr;
    srvs_.emplace_back(t, v);
    return v.Get();
}

ID3D11RenderTargetView* Quad::rtv(ID3D11Texture2D* t) {
    for (auto& p : rtvs_) if (p.first == t) return p.second.Get();
    ComPtr<ID3D11RenderTargetView> v;
    if (FAILED(gpu_->device->CreateRenderTargetView(t, nullptr, &v))) return nullptr;
    rtvs_.emplace_back(t, v);
    return v.Get();
}

void Quad::draw(ID3D11Texture2D* src, ID3D11Texture2D* dst, RECT r, float alpha, float u0, float v0, float u1, float v1) {
    auto* s = srv(src);
    auto* d = rtv(dst);
    if (!s || !d || !vs_) return;
    auto* c = gpu_->ctx.Get();
    const float a[8] = {alpha, 0, 0, 0, u0, v0, u1, v1};
    c->UpdateSubresource(cb_.Get(), 0, nullptr, a, 0, 0);
    D3D11_VIEWPORT vp{float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top), 0.f, 1.f};
    c->RSSetViewports(1, &vp);
    c->RSSetState(raster_.Get());
    c->OMSetRenderTargets(1, &d, nullptr);
    const float bf[4] = {0, 0, 0, 0};
    c->OMSetBlendState(blend_.Get(), bf, 0xffffffff);
    c->OMSetDepthStencilState(nullptr, 0);
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    c->VSSetShader(vs_.Get(), nullptr, 0);
    c->VSSetConstantBuffers(0, 1, cb_.GetAddressOf());
    c->PSSetShader(ps_.Get(), nullptr, 0);
    c->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());
    c->PSSetShaderResources(0, 1, &s);
    c->PSSetSamplers(0, 1, sampler_.GetAddressOf());
    c->Draw(4, 0);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
    ID3D11RenderTargetView* noRt = nullptr;
    c->OMSetRenderTargets(1, &noRt, nullptr);
}

}  // namespace zu
