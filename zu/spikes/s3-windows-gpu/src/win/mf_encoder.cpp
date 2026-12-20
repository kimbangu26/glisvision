#include "mf_encoder.h"

#include <codecapi.h>
#include <icodecapi.h>
#include <mferror.h>

#include <algorithm>
#include <chrono>

namespace zu {

namespace {

std::vector<ComPtr<IMFActivate>> enumHardwareEncoders() {
    MFT_REGISTER_TYPE_INFO inInfo{MFMediaType_Video, MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO outInfo{MFMediaType_Video, MFVideoFormat_H264};
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    std::vector<ComPtr<IMFActivate>> out;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &inInfo, &outInfo,
                         &acts, &count)))
        return out;
    for (UINT32 i = 0; i < count; ++i) {
        out.emplace_back(acts[i]);
        acts[i]->Release();
    }
    CoTaskMemFree(acts);
    return out;
}

std::string activateString(IMFActivate* a, const GUID& key) {
    WCHAR* s = nullptr;
    UINT32 len = 0;
    if (FAILED(a->GetAllocatedString(key, &s, &len))) return {};
    std::string r = narrow(std::wstring(s, len));
    CoTaskMemFree(s);
    return r;
}

void setCodecValue(ICodecAPI* api, const GUID& key, ULONG value, const char* label) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = value;
    HRESULT hr = api->SetValue(&key, &v);
    if (FAILED(hr)) std::fprintf(stderr, "[encodeur] réglage %s refusé (0x%08lX) : on continue\n", label, static_cast<unsigned long>(hr));
}

}  // namespace

std::vector<EncoderInfo> MfH264Encoder::list() {
    std::vector<EncoderInfo> r;
    for (auto& a : enumHardwareEncoders())
        r.push_back({activateString(a.Get(), MFT_FRIENDLY_NAME_Attribute), activateString(a.Get(), MFT_ENUM_HARDWARE_VENDOR_ID_Attribute)});
    return r;
}

bool MfH264Encoder::init(GpuContext& gpu, int width, int height, int fps, int bitrate, int encoderIndex, Output out) {
    width_ = width;
    height_ = height;
    fps_ = fps;
    out_ = std::move(out);
    QueryPerformanceFrequency(&freq_);

    auto acts = enumHardwareEncoders();
    if (acts.empty()) {
        std::fprintf(stderr, "[encodeur] aucun encodeur H.264 matériel trouvé (NVENC/QSV/AMF)\n");
        return false;
    }
    if (encoderIndex < 0 || encoderIndex >= int(acts.size())) encoderIndex = 0;
    name_ = activateString(acts[size_t(encoderIndex)].Get(), MFT_FRIENDLY_NAME_Attribute);
    ZU_TRY(acts[size_t(encoderIndex)]->ActivateObject(IID_PPV_ARGS(&mft_)));

    ComPtr<IMFAttributes> attr;
    ZU_TRY(mft_->GetAttributes(&attr));
    UINT32 isAsync = 0;
    attr->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
    if (!isAsync) {
        std::fprintf(stderr, "[encodeur] %s n'est pas asynchrone : non pris en charge par ce spike\n", name_.c_str());
        return false;
    }
    ZU_TRY(attr->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE));
    attr->SetUINT32(MF_LOW_LATENCY, TRUE);
    ZU_TRY(mft_.As(&events_));
    ZU_TRY(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(gpu.mfManager.Get())));

    ComPtr<ICodecAPI> api;
    if (SUCCEEDED(mft_->QueryInterface(IID_ICodecAPI, reinterpret_cast<void**>(api.ReleaseAndGetAddressOf())))) {
        setCodecValue(api.Get(), CODECAPI_AVLowLatencyMode, 1, "AVLowLatencyMode");
        setCodecValue(api.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR, "CBR");
        setCodecValue(api.Get(), CODECAPI_AVEncCommonMeanBitRate, ULONG(bitrate), "MeanBitRate");
        setCodecValue(api.Get(), CODECAPI_AVEncMPVGOPSize, ULONG(fps), "GOPSize");
        setCodecValue(api.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0, "BPictureCount");
    }

    // Type de sortie d'abord (exigé par les MFT d'encodage), puis type d'entrée.
    ComPtr<IMFMediaType> ot;
    ZU_TRY(MFCreateMediaType(&ot));
    ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    ot->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    ot->SetUINT32(MF_MT_AVG_BITRATE, UINT32(bitrate));
    ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    ot->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    MFSetAttributeSize(ot.Get(), MF_MT_FRAME_SIZE, UINT32(width), UINT32(height));
    MFSetAttributeRatio(ot.Get(), MF_MT_FRAME_RATE, UINT32(fps), 1);
    MFSetAttributeRatio(ot.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    ZU_TRY(mft_->SetOutputType(0, ot.Get(), 0));

    bool inputSet = false;
    for (DWORD i = 0; !inputSet; ++i) {
        ComPtr<IMFMediaType> it;
        HRESULT hr = mft_->GetInputAvailableType(0, i, &it);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr)) break;
        GUID sub{};
        it->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub != MFVideoFormat_NV12) continue;
        MFSetAttributeSize(it.Get(), MF_MT_FRAME_SIZE, UINT32(width), UINT32(height));
        MFSetAttributeRatio(it.Get(), MF_MT_FRAME_RATE, UINT32(fps), 1);
        it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        inputSet = SUCCEEDED(mft_->SetInputType(0, it.Get(), 0));
    }
    if (!inputSet) { std::fprintf(stderr, "[encodeur] entrée NV12 refusée par %s\n", name_.c_str()); return false; }

    MFT_OUTPUT_STREAM_INFO si{};
    ZU_TRY(mft_->GetOutputStreamInfo(0, &si));
    providesSamples_ = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    outBufferSize_ = std::max<DWORD>(si.cbSize, DWORD(width) * DWORD(height));

    ZU_TRY(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    ZU_TRY(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    running_ = true;
    thread_ = std::thread([this] { loop(); });
    return true;
}

bool MfH264Encoder::submit(ID3D11Texture2D* nv12, int64_t pts90k) {
    ComPtr<IMFMediaBuffer> buf;
    if (!hrOk(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12, 0, FALSE, &buf), "MFCreateDXGISurfaceBuffer")) return false;
    ComPtr<IMF2DBuffer> b2;
    DWORD len = 0;
    if (SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->GetContiguousLength(&len))) buf->SetCurrentLength(len);
    ComPtr<IMFSample> s;
    if (FAILED(MFCreateSample(&s))) return false;
    s->AddBuffer(buf.Get());
    s->SetSampleTime(pts90k * 1000 / 9);
    s->SetSampleDuration(10'000'000 / fps_);
    Pending p{s, pts90k, {}};
    QueryPerformanceCounter(&p.submitted);
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (queue_.size() >= 2) { ++dropped_; return false; }   // encodeur en retard : on ne bloque jamais le compositeur
        queue_.push_back(std::move(p));
    }
    ++framesIn_;
    cv_.notify_one();
    return true;
}

void MfH264Encoder::loop() {
    int needInput = 0;
    while (running_) {
        ComPtr<IMFMediaEvent> ev;
        HRESULT hr = events_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) {
            std::unique_lock<std::mutex> lk(mu_);
            if (needInput > 0 && !queue_.empty()) {
                Pending p = std::move(queue_.front());
                queue_.pop_front();
                inFlight_.emplace_back(p.pts90k, p.submitted);
                lk.unlock();
                if (hrOk(mft_->ProcessInput(0, p.sample.Get(), 0), "encoder ProcessInput")) --needInput;
            } else {
                cv_.wait_for(lk, std::chrono::milliseconds(2));
            }
            continue;
        }
        if (FAILED(hr)) { hrOk(hr, "encoder GetEvent"); break; }
        MediaEventType type = MEUnknown;
        ev->GetType(&type);
        if (type == METransformNeedInput) ++needInput;
        else if (type == METransformHaveOutput) processOutput();
    }
}

bool MfH264Encoder::processOutput() {
    MFT_OUTPUT_DATA_BUFFER out{};
    ComPtr<IMFSample> own;
    if (!providesSamples_) {
        ComPtr<IMFMediaBuffer> mb;
        if (FAILED(MFCreateMemoryBuffer(outBufferSize_, &mb)) || FAILED(MFCreateSample(&own))) return false;
        own->AddBuffer(mb.Get());
        out.pSample = own.Get();
    }
    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &out, &status);
    if (out.pEvents) out.pEvents->Release();
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        ComPtr<IMFMediaType> t;
        if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &t))) mft_->SetOutputType(0, t.Get(), 0);
        return true;
    }
    if (!hrOk(hr, "encoder ProcessOutput")) return false;
    ComPtr<IMFSample> s;
    if (providesSamples_) s.Attach(out.pSample);
    else s = own;
    if (!s) return false;

    LONGLONG t = 0;
    s->GetSampleTime(&t);
    const int64_t pts = t * 9 / 1000;
    UINT32 clean = 0;
    s->GetUINT32(MFSampleExtension_CleanPoint, &clean);
    ComPtr<IMFMediaBuffer> mb;
    if (FAILED(s->ConvertToContiguousBuffer(&mb))) return false;
    BYTE* data = nullptr;
    DWORD len = 0;
    if (FAILED(mb->Lock(&data, nullptr, &len))) return false;
    out_(data, len, pts, clean != 0);       // flux compressé : la copie vers le fichier/réseau est normale
    mb->Unlock();
    ++framesOut_;
    bytesOut_ += len;

    // Latence d'encodage : soumission -> sortie, pour le PTS correspondant
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    std::lock_guard<std::mutex> lk(mu_);
    while (!inFlight_.empty() && inFlight_.front().first < pts) inFlight_.pop_front();
    if (!inFlight_.empty() && inFlight_.front().first == pts) {
        double ms = double(now.QuadPart - inFlight_.front().second.QuadPart) * 1000.0 / double(freq_.QuadPart);
        avgLatencyMs_ = avgLatencyMs_ * 0.9 + ms * 0.1;
        inFlight_.pop_front();
    }
    return true;
}

void MfH264Encoder::stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    ComPtr<IMFShutdown> sd;
    if (mft_ && SUCCEEDED(mft_.As(&sd))) sd->Shutdown();
}

}  // namespace zu
