#include "mf_decoder.h"

#include <codecapi.h>
#include <mferror.h>
#include <wmcodecdsp.h>

#include <vector>

namespace zu {

bool MfH264Decoder::init(GpuContext& gpu, int width, int height) {
    width_ = width;
    height_ = height;
    ZU_TRY(CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft_)));

    ComPtr<IMFAttributes> attr;
    ZU_TRY(mft_->GetAttributes(&attr));
    UINT32 aware = 0;
    d3dAware_ = SUCCEEDED(attr->GetUINT32(MF_SA_D3D11_AWARE, &aware)) && aware;
    if (!d3dAware_) {
        std::fprintf(stderr, "[décodeur] la MFT H.264 n'est pas compatible D3D11 : abandon (pas de repli logiciel dans ce spike)\n");
        return false;
    }
    attr->SetUINT32(MF_LOW_LATENCY, TRUE);
    ComPtr<ICodecAPI> codecApi;
    if (SUCCEEDED(mft_->QueryInterface(IID_ICodecAPI, reinterpret_cast<void**>(codecApi.ReleaseAndGetAddressOf())))) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = 1;
        codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    }
    // Branche le décodeur sur NOTRE périphérique D3D11 : ses surfaces sont directement utilisables par le compositeur.
    ZU_TRY(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(gpu.mfManager.Get())));

    ComPtr<IMFMediaType> in;
    ZU_TRY(MFCreateMediaType(&in));
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, UINT32(width), UINT32(height));
    ZU_TRY(mft_->SetInputType(0, in.Get(), 0));
    if (!setOutputNv12()) return false;

    MFT_OUTPUT_STREAM_INFO info{};
    ZU_TRY(mft_->GetOutputStreamInfo(0, &info));
    providesSamples_ = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    if (!providesSamples_) {
        std::fprintf(stderr, "[décodeur] la MFT ne fournit pas ses surfaces D3D11 : abandon\n");
        return false;
    }
    ZU_TRY(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    ZU_TRY(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    return true;
}

bool MfH264Decoder::setOutputNv12() {
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> t;
        HRESULT hr = mft_->GetOutputAvailableType(0, i, &t);
        if (hr == MF_E_NO_MORE_TYPES) break;
        ZU_TRY(hr);
        GUID sub{};
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub == MFVideoFormat_NV12) {
            ZU_TRY(mft_->SetOutputType(0, t.Get(), 0));
            return true;
        }
    }
    std::fprintf(stderr, "[décodeur] pas de sortie NV12 disponible\n");
    return false;
}

bool MfH264Decoder::decode(const uint8_t* au, size_t len, int64_t pts90k, const std::function<void(FramePtr)>& onFrame) {
    ComPtr<IMFMediaBuffer> buf;
    ZU_TRY(MFCreateMemoryBuffer(DWORD(len), &buf));
    BYTE* dst = nullptr;
    ZU_TRY(buf->Lock(&dst, nullptr, nullptr));
    memcpy(dst, au, len);   // copie du flux COMPRESSÉ (quelques dizaines de ko) : autorisée, ce n'est pas une image
    buf->Unlock();
    buf->SetCurrentLength(DWORD(len));
    ComPtr<IMFSample> s;
    ZU_TRY(MFCreateSample(&s));
    s->AddBuffer(buf.Get());
    s->SetSampleTime(pts90k * 1000 / 9);           // 90 kHz -> unités de 100 ns
    s->SetSampleDuration(333333);

    HRESULT hr = mft_->ProcessInput(0, s.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        if (!drain(onFrame)) return false;
        hr = mft_->ProcessInput(0, s.Get(), 0);
    }
    if (!hrOk(hr, "decoder ProcessInput")) return false;
    return drain(onFrame);
}

bool MfH264Decoder::drain(const std::function<void(FramePtr)>& onFrame) {
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER out{};
        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &out, &status);
        if (out.pEvents) out.pEvents->Release();
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {    // changement de format (taille, alignement)
            if (out.pSample) out.pSample->Release();
            if (!setOutputNv12()) return false;
            continue;
        }
        if (!hrOk(hr, "decoder ProcessOutput")) { if (out.pSample) out.pSample->Release(); return false; }
        if (!out.pSample) continue;

        auto f = std::make_shared<DecodedFrame>();
        f->sample.Attach(out.pSample);
        LONGLONG t = 0;
        f->sample->GetSampleTime(&t);
        f->pts90k = t * 9 / 1000;
        f->width = width_;
        f->height = height_;
        ComPtr<IMFMediaBuffer> mb;
        ComPtr<IMFDXGIBuffer> dxgi;
        if (FAILED(f->sample->GetBufferByIndex(0, &mb)) || FAILED(mb.As(&dxgi))) {
            std::fprintf(stderr, "[décodeur] la sortie n'est pas une surface DXGI : copie CPU refusée\n");
            return false;
        }
        ZU_TRY(dxgi->GetResource(IID_PPV_ARGS(&f->texture)));
        dxgi->GetSubresourceIndex(&f->subresource);
        onFrame(std::move(f));
    }
}

}  // namespace zu
