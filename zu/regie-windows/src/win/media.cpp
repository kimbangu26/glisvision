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
    if (FAILED(hr)) {
        audioOnly_ = true;   // pas d'image : peut-être un fichier son
        reader_.Reset();
    } else {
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
    }
    // Son : un second lecteur, sortie PCM 16 bits (le mélangeur rééchantillonne)
    if (SUCCEEDED(MFCreateSourceReaderFromURL(path_.c_str(), nullptr, &audioReader_))) {
        audioReader_->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        audioReader_->SetStreamSelection(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE);
        ComPtr<IMFMediaType> at;
        MFCreateMediaType(&at);
        at->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        at->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        at->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        if (SUCCEEDED(audioReader_->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, at.Get()))) {
            ComPtr<IMFMediaType> cur;
            audioReader_->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &cur);
            pcm_.rate = int(MFGetAttributeUINT32(cur.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0));
            pcm_.channels = int(MFGetAttributeUINT32(cur.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0));
            hasAudio_ = pcm_.rate > 0 && pcm_.channels > 0;
        }
        if (!hasAudio_) audioReader_.Reset();
    }
    if (audioOnly_ && !hasAudio_) { std::printf("[média] %s : ni image ni son lisibles\n", label_.c_str()); return false; }
    IMFSourceReader* any = reader_ ? reader_.Get() : audioReader_.Get();
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(any->GetPresentationAttribute(DWORD(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &v))) durationS_ = double(v.uhVal.QuadPart) / 1e7;
    PropVariantClear(&v);
    std::printf("[média] %s : %dx%d, %.1f s%s%s\n", label_.c_str(), width_, height_, durationS_, hasAudio_ ? ", son" : "", audioOnly_ ? " (son seul)" : "");
    if (audioOnly_) paused_ = true;   // un fichier son attend qu'on le lance (musique d'attente…)
    if (audioOnly_) {   // image noire 1920x1080 pour un fichier son
        D3D11_TEXTURE2D_DESC d{};
        d.Width = 1920; d.Height = 1080; d.MipLevels = 1; d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        std::vector<uint32_t> px(size_t(1920) * 1080, 0xFF0B0D12);
        D3D11_SUBRESOURCE_DATA init{px.data(), 1920 * 4, 0};
        auto f = std::make_shared<DecodedFrame>();
        if (SUCCEEDED(gpu_.device->CreateTexture2D(&d, &init, &f->texture))) {
            f->width = 1920; f->height = 1080; f->rgb = true;
            publish(f);
        }
    }
    baseTime_ = std::chrono::steady_clock::now();
    connected_ = true;
    if (reader_) thread_ = std::thread([this] { run(); });
    if (audioReader_) audioThread_ = std::thread([this] { runAudio(); });
    return true;
}

void VideoFileSource::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    if (audioThread_.joinable()) audioThread_.join();
}

double VideoFileSource::clockPos() const {
    std::lock_guard<std::mutex> lk(clockMu_);
    if (paused_) return basePos_;
    return basePos_ + std::chrono::duration<double>(std::chrono::steady_clock::now() - baseTime_).count();
}
double VideoFileSource::positionS() const { return std::clamp(clockPos(), 0.0, durationS_ > 0 ? durationS_ : 1e9); }

void VideoFileSource::play() {
    std::lock_guard<std::mutex> lk(clockMu_);
    if (ended_) { ended_ = false; basePos_ = 0; seekTo_ = 0; ++gen_; }
    if (!paused_) return;
    baseTime_ = std::chrono::steady_clock::now();
    paused_ = false;
}
void VideoFileSource::pause() {
    std::lock_guard<std::mutex> lk(clockMu_);
    if (paused_) return;
    basePos_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - baseTime_).count();
    paused_ = true;
}
void VideoFileSource::seek(double s) {
    std::lock_guard<std::mutex> lk(clockMu_);
    s = std::clamp(s, 0.0, std::max(0.0, durationS_ - 0.05));
    basePos_ = s;
    baseTime_ = std::chrono::steady_clock::now();
    ended_ = false;
    seekTo_ = s;
    ++gen_;
}

VideoFileSource::Pcm VideoFileSource::takePcm() {
    std::lock_guard<std::mutex> lk(pcmMu_);
    Pcm out;
    out.rate = pcm_.rate;
    out.channels = pcm_.channels;
    if (pcm_.data.empty() || !pcm_.channels || !pcm_.rate) return out;
    // Les décodeurs (MP3…) livrent parfois des paquets d'une demi-seconde : on ne donne que ce que l'horloge atteint (+80 ms).
    const double ahead = clockPos() + 0.08 - pcmT0_;
    if (ahead <= 0) return out;
    const size_t frames = std::min(pcm_.data.size() / size_t(pcm_.channels), size_t(ahead * pcm_.rate));
    const size_t n = frames * size_t(pcm_.channels);
    out.data.assign(pcm_.data.begin(), pcm_.data.begin() + std::ptrdiff_t(n));
    pcm_.data.erase(pcm_.data.begin(), pcm_.data.begin() + std::ptrdiff_t(n));
    pcmT0_ += double(frames) / pcm_.rate;
    return out;
}

namespace {
void seekReader(IMFSourceReader* r, double s) {
    PROPVARIANT p;
    PropVariantInit(&p);
    p.vt = VT_I8;
    p.hVal.QuadPart = LONGLONG(s * 1e7);
    r->SetCurrentPosition(GUID_NULL, p);
}
}  // namespace

void VideoFileSource::run() {
    int gen = gen_;
    while (running_) {
        if (gen != gen_) { gen = gen_; seekReader(reader_.Get(), seekTo_); }
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        const HRESULT hr = reader_->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &idx, &flags, &ts, &s);
        if (FAILED(hr)) { std::printf("[média] %s : erreur de lecture 0x%08lX\n", label_.c_str(), static_cast<unsigned long>(hr)); break; }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (loop) seek(0);   // en boucle : les deux lecteurs repartent du début
            else {               // arrêt sur la dernière image
                {
                    std::lock_guard<std::mutex> lk(clockMu_);
                    basePos_ = durationS_;
                    paused_ = true;
                }
                ended_ = true;
                while (running_ && gen == gen_) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            continue;
        }
        if (!s) continue;
        // Rythme réel : on attend que l'horloge du média atteigne l'image (en pause, on garde la première image).
        const double t = double(ts) / 1e7;
        bool shown = false;
        for (;;) {
            if (!running_ || gen != gen_) break;
            const double now = clockPos();
            if (now + 0.005 >= t) { shown = true; break; }
            if (paused_ && !shown && t - now < 0.5) { shown = true; break; }   // image affichée après un saut en pause
            std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(int((t - now) * 1000), 1, 20)));
        }
        if (!shown) continue;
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
        // en pause : on attend la reprise ou un saut
        while (running_ && paused_ && gen == gen_) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void VideoFileSource::runAudio() {
    int gen = gen_;
    while (running_) {
        if (gen != gen_) { gen = gen_; seekReader(audioReader_.Get(), seekTo_); std::lock_guard<std::mutex> lk(pcmMu_); pcm_.data.clear(); }
        if (paused_ || ended_) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (const HRESULT hr = audioReader_->ReadSample(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, &idx, &flags, &ts, &s); FAILED(hr)) {
            std::printf("[média] %s : erreur de lecture du son 0x%08lX\n", label_.c_str(), static_cast<unsigned long>(hr));
            break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (audioOnly_) {   // fichier son : c'est lui qui donne la fin
                if (loop) seek(0);
                else { { std::lock_guard<std::mutex> lk(clockMu_); basePos_ = durationS_; paused_ = true; } ended_ = true; }
            }
            while (running_ && gen == gen_) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (!s) continue;
        const double t = double(ts) / 1e7;
        // on livre le son 80 ms en avance sur l'horloge (le mélangeur garde sa propre réserve)
        while (running_ && gen == gen_ && !paused_ && t > clockPos() + 0.08) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (gen != gen_ || paused_) continue;
        if (t + 0.2 < clockPos()) continue;   // en retard (après un saut) : on jette
        ComPtr<IMFMediaBuffer> b;
        if (FAILED(s->ConvertToContiguousBuffer(&b))) continue;
        BYTE* d = nullptr;
        DWORD len = 0;
        if (FAILED(b->Lock(&d, nullptr, &len))) continue;
        {
            std::lock_guard<std::mutex> lk(pcmMu_);
            const auto* p = reinterpret_cast<const int16_t*>(d);
            if (pcm_.data.empty()) pcmT0_ = t;
            pcm_.data.insert(pcm_.data.end(), p, p + len / 2);
            const size_t cap = size_t(pcm_.rate * pcm_.channels) * 2;   // 2 s au plus en attente
            if (pcm_.data.size() > cap) {
                const size_t drop = (pcm_.data.size() - cap) / size_t(pcm_.channels) * size_t(pcm_.channels);
                pcm_.data.erase(pcm_.data.begin(), pcm_.data.begin() + std::ptrdiff_t(drop));
                pcmT0_ += double(drop / size_t(pcm_.channels)) / pcm_.rate;
            }
        }
        b->Unlock();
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
