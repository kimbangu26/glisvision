#include "compositor.h"

#include <algorithm>

namespace zu {

namespace {
ComPtr<ID3D11Texture2D> makeTex(ID3D11Device* dev, int w, int h, DXGI_FORMAT fmt, UINT bind) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = UINT(w);
    d.Height = UINT(h);
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = bind;
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &t))) return nullptr;
    return t;
}
}  // namespace

bool Compositor::init(GpuContext& gpu, int width, int height) {
    gpu_ = &gpu;
    w_ = width;
    h_ = height;
    const UINT bind = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    pgm_ = makeTex(gpu.device.Get(), w_, h_, DXGI_FORMAT_B8G8R8A8_UNORM, bind);
    mv_ = makeTex(gpu.device.Get(), w_, h_, DXGI_FORMAT_B8G8R8A8_UNORM, bind);
    if (!pgm_ || !mv_) { std::fprintf(stderr, "[compositeur] création des surfaces BGRA impossible\n"); return false; }
    if (FAILED(gpu.ctx.As(&ctx1_))) std::printf("[compositeur] D3D11.1 indisponible : pas de cadre PROGRAM dans MULTIVIEW\n");

    for (int i = 0; i < kQ; ++i) {
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        gpu.device->CreateQuery(&qd, &qDisjoint_[i]);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        gpu.device->CreateQuery(&qd, &qBegin_[i]);
        gpu.device->CreateQuery(&qd, &qEnd_[i]);
    }
    return true;
}

ComPtr<ID3D11Texture2D> Compositor::createNv12() const {
    auto t = makeTex(gpu_->device.Get(), w_, h_, DXGI_FORMAT_NV12, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    if (!t) t = makeTex(gpu_->device.Get(), w_, h_, DXGI_FORMAT_NV12, D3D11_BIND_RENDER_TARGET);
    return t;
}

Compositor::Vp* Compositor::processor(int inW, int inH, bool rgbInput) {
    auto key = std::make_tuple(inW, inH, rgbInput);
    auto it = vps_.find(key);
    if (it != vps_.end()) return &it->second;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate = {30, 1};
    cd.InputWidth = UINT(inW);
    cd.InputHeight = UINT(inH);
    cd.OutputFrameRate = {30, 1};
    cd.OutputWidth = UINT(w_);
    cd.OutputHeight = UINT(h_);
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    Vp v;
    if (!hrOk(gpu_->vdev->CreateVideoProcessorEnumerator(&cd, &v.en), "CreateVideoProcessorEnumerator")) return nullptr;
    if (!hrOk(gpu_->vdev->CreateVideoProcessor(v.en.Get(), 0, &v.vp), "CreateVideoProcessor")) return nullptr;

    auto* vc = gpu_->vctx.Get();
    vc->VideoProcessorSetStreamFrameFormat(v.vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    vc->VideoProcessorSetStreamAutoProcessingMode(v.vp.Get(), 0, FALSE);
    // Espaces colorimétriques : YCbCr BT.709 « studio » (16-235) <-> RGB plein (0-255).
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE ycc{};
    ycc.YCbCr_Matrix = 1;                       // BT.709
    ycc.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{};
    rgb.RGB_Range = 0;                          // 0-255
    vc->VideoProcessorSetStreamColorSpace(v.vp.Get(), 0, rgbInput ? &rgb : &ycc);
    vc->VideoProcessorSetOutputColorSpace(v.vp.Get(), rgbInput ? &ycc : &rgb);
    return &vps_.emplace(key, std::move(v)).first->second;
}

ID3D11VideoProcessorOutputView* Compositor::outputView(Vp& vp, ID3D11Texture2D* tex) {
    auto key = std::make_pair(vp.en.Get(), tex);
    auto it = outViews_.find(key);
    if (it != outViews_.end()) return it->second.Get();
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od{};
    od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorOutputView> ov;
    if (!hrOk(gpu_->vdev->CreateVideoProcessorOutputView(tex, vp.en.Get(), &od, &ov), "CreateVideoProcessorOutputView")) return nullptr;
    return outViews_.emplace(key, ov).first->second.Get();
}

ID3D11RenderTargetView* Compositor::rtv(ID3D11Texture2D* bgra) {
    auto& v = rtvs_[bgra];
    if (!v) gpu_->device->CreateRenderTargetView(bgra, nullptr, &v);
    return v.Get();
}

void Compositor::clear(ID3D11Texture2D* bgra, float r, float g, float b) {
    const float c[4] = {r, g, b, 1.f};
    if (auto* v = rtv(bgra)) gpu_->ctx->ClearRenderTargetView(v, c);
}

RECT Compositor::fitRect(int fw, int fh, RECT dst) {
    const LONG dw = dst.right - dst.left, dh = dst.bottom - dst.top;
    LONG w = dw, h = LONG(int64_t(dw) * fh / std::max(1, fw));
    if (h > dh) { h = dh; w = LONG(int64_t(dh) * fw / std::max(1, fh)); }
    RECT r{dst.left + (dw - w) / 2, dst.top + (dh - h) / 2, 0, 0};
    r.right = r.left + w;
    r.bottom = r.top + h;
    return r;
}

void Compositor::outline(ID3D11Texture2D* bgra, RECT r, int t, float red, float green, float blue) {
    auto* v = rtv(bgra);
    if (!ctx1_ || !v || t <= 0) return;
    const LONG L = std::max<LONG>(0, r.left - t), T = std::max<LONG>(0, r.top - t);
    const LONG R = std::min<LONG>(w_, r.right + t), B = std::min<LONG>(h_, r.bottom + t);
    const D3D11_RECT bands[4] = {
        {L, T, R, r.top},          // haut
        {L, r.bottom, R, B},       // bas
        {L, r.top, r.left, r.bottom},   // gauche
        {r.right, r.top, R, r.bottom},  // droite
    };
    const float c[4] = {red, green, blue, 1.f};
    ctx1_->ClearView(v, c, bands, 4);
}

bool Compositor::blit(const DecodedFrame& f, ID3D11Texture2D* dstBgra, RECT dst) {
    Vp* vp = processor(f.width, f.height, false);
    if (!vp) return false;
    ID3D11VideoProcessorOutputView* ov = outputView(*vp, dstBgra);
    if (!ov) return false;

    // Vue d'entrée sur la tranche du pool du décodeur (créée à chaque image : coût faible, pas de copie).
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id{};
    id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    id.Texture2D.ArraySlice = f.subresource;
    ComPtr<ID3D11VideoProcessorInputView> iv;
    if (!hrOk(gpu_->vdev->CreateVideoProcessorInputView(f.texture.Get(), vp->en.Get(), &id, &iv), "CreateVideoProcessorInputView"))
        return false;

    // Rapport d'aspect conservé : bandes noires si nécessaire.
    const RECT r = fitRect(f.width, f.height, dst);
    RECT src{0, 0, f.width, f.height};

    auto* vc = gpu_->vctx.Get();
    vc->VideoProcessorSetStreamSourceRect(vp->vp.Get(), 0, TRUE, &src);
    vc->VideoProcessorSetStreamDestRect(vp->vp.Get(), 0, TRUE, &r);
    // La zone cible est limitée au rectangle : le reste de la surface n'est pas touché (mosaïque).
    vc->VideoProcessorSetOutputTargetRect(vp->vp.Get(), TRUE, &r);
    D3D11_VIDEO_PROCESSOR_STREAM s{};
    s.Enable = TRUE;
    s.pInputSurface = iv.Get();
    return hrOk(vc->VideoProcessorBlt(vp->vp.Get(), ov, 0, 1, &s), "VideoProcessorBlt");
}

bool Compositor::toNv12(ID3D11Texture2D* srcBgra, ID3D11Texture2D* dstNv12) {
    Vp* vp = processor(w_, h_, true);
    if (!vp) return false;
    ID3D11VideoProcessorOutputView* ov = outputView(*vp, dstNv12);
    if (!ov) return false;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id{};
    id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> iv;
    if (!hrOk(gpu_->vdev->CreateVideoProcessorInputView(srcBgra, vp->en.Get(), &id, &iv), "CreateVideoProcessorInputView(BGRA)"))
        return false;
    RECT full{0, 0, w_, h_};
    auto* vc = gpu_->vctx.Get();
    vc->VideoProcessorSetStreamSourceRect(vp->vp.Get(), 0, TRUE, &full);
    vc->VideoProcessorSetStreamDestRect(vp->vp.Get(), 0, TRUE, &full);
    vc->VideoProcessorSetOutputTargetRect(vp->vp.Get(), TRUE, &full);
    D3D11_VIDEO_PROCESSOR_STREAM s{};
    s.Enable = TRUE;
    s.pInputSurface = iv.Get();
    return hrOk(vc->VideoProcessorBlt(vp->vp.Get(), ov, 0, 1, &s), "VideoProcessorBlt(NV12)");
}

void Compositor::gpuTimerBegin() {
    auto* c = gpu_->ctx.Get();
    c->Begin(qDisjoint_[qIndex_].Get());
    c->End(qBegin_[qIndex_].Get());
}

void Compositor::gpuTimerEnd() {
    auto* c = gpu_->ctx.Get();
    c->End(qEnd_[qIndex_].Get());
    c->End(qDisjoint_[qIndex_].Get());
    qIndex_ = (qIndex_ + 1) % kQ;
    if (++qIssued_ < kQ) return;
    // Lecture de la mesure la plus ancienne (kQ-1 images de retard) sans bloquer le GPU.
    const int i = qIndex_;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    UINT64 t0 = 0, t1 = 0;
    if (c->GetData(qDisjoint_[i].Get(), &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
        c->GetData(qBegin_[i].Get(), &t0, sizeof t0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
        c->GetData(qEnd_[i].Get(), &t1, sizeof t1, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !dj.Disjoint && dj.Frequency) {
        lastGpuMs_ = double(t1 - t0) * 1000.0 / double(dj.Frequency);
    }
}

}  // namespace zu

namespace zu {
ComPtr<ID3D11Texture2D> Compositor::createBgra() const {
    return makeTex(gpu_->device.Get(), w_, h_, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
}
}  // namespace zu
