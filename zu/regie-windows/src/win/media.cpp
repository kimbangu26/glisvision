#include "media.h"

#include <mferror.h>
#include <wincodec.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <vector>

namespace zu {

bool isPicturePath(const std::wstring& path) {
    std::wstring e = path.substr(path.find_last_of(L'.') + 1);
    for (auto& c : e) c = wchar_t(std::towlower(c));
    return e == L"png" || e == L"jpg" || e == L"jpeg" || e == L"bmp" || e == L"gif" || e == L"tif" || e == L"tiff";
}

// ---------------------------------------------------------------- images (WIC)

bool loadPicture(GpuContext& gpu, const std::wstring& path, Picture& out) {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrame(0, &frame)) || FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    UINT w = 0, h = 0;
    conv->GetSize(&w, &h);
    // Limite matérielle prudente ; les images plus grandes sont réduites par le processeur vidéo à l'affichage.
    if (!w || !h || w > 8192 || h > 8192) return false;
    std::vector<uint8_t> px(size_t(w) * h * 4);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, UINT(px.size()), px.data()))) return false;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    D3D11_SUBRESOURCE_DATA init{px.data(), w * 4, 0};
    if (FAILED(gpu.device->CreateTexture2D(&d, &init, &out.texture))) return false;
    out.width = int(w);
    out.height = int(h);
    return true;
}

ImageSource::ImageSource(GpuContext& gpu, std::string label, const Picture& pic) : Source(gpu, std::move(label)) {
    auto f = std::make_shared<DecodedFrame>();
    f->texture = pic.texture;
    f->width = pic.width & ~1;
    f->height = pic.height & ~1;
    f->rgb = true;
    publish(f);
    connected_ = true;
}

// ---------------------------------------------------------------- fichiers vidéo (Source Reader)

VideoFileSource::VideoFileSource(GpuContext& gpu, std::string label, std::wstring path)
    : Source(gpu, std::move(label)), path_(std::move(path)) {}

bool VideoFileSource::open() {
    ComPtr<IMFAttributes> a;
    MFCreateAttributes(&a, 4);
    a->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, gpu_.mfManager.Get());          // décodage dans des textures D3D11
    a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    a->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);       // conversion en NV12 si besoin
    HRESULT hr = MFCreateSourceReaderFromURL(path_.c_str(), a.Get(), &reader_);
    if (FAILED(hr)) { std::printf("[média] %s : lecture impossible (0x%08lX)\n", label_.c_str(), static_cast<unsigned long>(hr)); return false; }
    reader_->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader_->SetStreamSelection(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
    ComPtr<IMFMediaType> t;
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = reader_->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, t.Get());
    if (FAILED(hr)) { std::printf("[média] %s : format vidéo non pris en charge (0x%08lX)\n", label_.c_str(), static_cast<unsigned long>(hr)); return false; }
    ComPtr<IMFMediaType> cur;
    reader_->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur);
    UINT32 w = 0, h = 0;
    MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h);
    width_ = int(w);
    height_ = int(h);
    // Zone utile (certaines vidéos 1080p sont codées en 1088 lignes)
    MFVideoArea area{};
    if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr))) {
        width_ = int(area.Area.cx);
        height_ = int(area.Area.cy);
    }
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(reader_->GetPresentationAttribute(DWORD(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &v)))
        durationS_ = double(v.uhVal.QuadPart) / 1e7;
    PropVariantClear(&v);
    std::printf("[média] %s : %dx%d, %.1f s\n", label_.c_str(), width_, height_, durationS_);
    connected_ = true;
    thread_ = std::thread([this] { run(); });
    return true;
}

void VideoFileSource::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void VideoFileSource::run() {
    using clock = std::chrono::steady_clock;
    auto start = clock::now();
    int64_t firstTs = -1;
    while (running_) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        const HRESULT hr = reader_->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &idx, &flags, &ts, &s);
        if (FAILED(hr)) { std::printf("[média] %s : erreur de lecture 0x%08lX\n", label_.c_str(), static_cast<unsigned long>(hr)); break; }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {   // en boucle
            PROPVARIANT p;
            PropVariantInit(&p);
            p.vt = VT_I8;
            p.hVal.QuadPart = 0;
            reader_->SetCurrentPosition(GUID_NULL, p);
            start = clock::now();
            firstTs = -1;
            continue;
        }
        if (!s) continue;
        if (firstTs < 0) { firstTs = ts; start = clock::now(); }
        // Rythme réel : on attend l'instant de présentation de l'image.
        const auto due = start + std::chrono::microseconds((ts - firstTs) / 10);
        while (running_ && clock::now() < due) std::this_thread::sleep_for(std::min<clock::duration>(due - clock::now(), std::chrono::milliseconds(20)));
        positionS_ = double(ts) / 1e7;

        ComPtr<IMFMediaBuffer> b;
        ComPtr<IMFDXGIBuffer> db;
        if (FAILED(s->GetBufferByIndex(0, &b)) || FAILED(b.As(&db))) continue;   // pas de texture : décodage logiciel refusé
        auto f = std::make_shared<DecodedFrame>();
        f->sample = s;
        if (FAILED(db->GetResource(IID_PPV_ARGS(&f->texture)))) continue;
        db->GetSubresourceIndex(&f->subresource);
        f->width = width_;
        f->height = height_;
        f->pts90k = ts * 9 / 1000;
        publish(std::move(f));
    }
}

}  // namespace zu

namespace zu {

bool savePicture(GpuContext& gpu, ID3D11Texture2D* src, const std::wstring& path) {
    D3D11_TEXTURE2D_DESC d{};
    src->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(gpu.device->CreateTexture2D(&d, nullptr, &staging))) return false;
    gpu.ctx->CopyResource(staging.Get(), src);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(gpu.ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    std::vector<uint8_t> px(size_t(d.Width) * d.Height * 4);
    for (UINT y = 0; y < d.Height; ++y) {
        const uint8_t* row = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
        uint8_t* out = px.data() + size_t(y) * d.Width * 4;
        std::memcpy(out, row, size_t(d.Width) * 4);
        for (UINT x = 0; x < d.Width; ++x) out[x * 4 + 3] = 255;   // vignette opaque
    }
    gpu.ctx->Unmap(staging.Get(), 0);

    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(d.Width, d.Height)))
        return false;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt)) || fmt != GUID_WICPixelFormat32bppBGRA ||
        FAILED(frame->WritePixels(d.Height, d.Width * 4, UINT(px.size()), px.data())) || FAILED(frame->Commit()) || FAILED(enc->Commit()))
        return false;
    return true;
}

}  // namespace zu
