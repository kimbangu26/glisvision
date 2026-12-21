#include "audio_out.h"

#include <mfapi.h>
#include <mferror.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace zu {

namespace {
const int kRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};

// Taille d'une trame ADTS (en-tête compris) ; 0 si l'en-tête est invalide.
size_t adtsLength(const uint8_t* p, size_t n) {
    if (n < 7 || p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return 0;
    return (size_t(p[3] & 0x03) << 11) | (size_t(p[4]) << 3) | (p[5] >> 5);
}
}  // namespace

void AudioMonitor::push(const uint8_t* p, size_t n) {
    if (failed_) return;
    while (n >= 7) {
        const size_t len = adtsLength(p, n);
        if (len < 7 || len > n) return;   // trame tronquée ou flux désynchronisé : on attend le paquet suivant
        const int rate = kRates[std::min((p[2] >> 2) & 0x0F, 12)];
        const int ch = ((p[2] & 1) << 2) | (p[3] >> 6);
        if (!dec_ || rate != rate_ || ch != channels_) {
            if (!open(rate, ch ? ch : 1)) { failed_ = true; return; }
        }
        decodeFrame(p, len);
        p += len;
        n -= len;
    }
}

void AudioMonitor::reset() {
    if (dec_) dec_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
}

void AudioMonitor::stop() {
    if (client_) client_->Stop();
    render_.Reset();
    client_.Reset();
    dec_.Reset();
}

bool AudioMonitor::open(int rate, int channels) {
    stop();
    rate_ = rate;
    channels_ = channels;
    primed_ = false;

    // --- décodeur AAC de Windows (MFT)
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Audio, MFAudioFormat_AAC};
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_AUDIO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, nullptr, &acts, &count)) || !count) {
        status_ = "écoute : décodeur AAC introuvable";
        std::printf("[audio] %s\n", status_.c_str());
        return false;
    }
    HRESULT hr = acts[0]->ActivateObject(IID_PPV_ARGS(&dec_));
    for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
    CoTaskMemFree(acts);
    if (FAILED(hr)) return false;

    ComPtr<IMFMediaType> it;
    MFCreateMediaType(&it);
    it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    it->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    it->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, UINT32(rate));
    it->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, UINT32(channels));
    it->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    it->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 1);                       // ADTS
    it->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
    // Fin de HEAACWAVEINFO : wPayloadType = 1 (ADTS), wAudioProfileLevelIndication = 0xFE, le reste à zéro.
    const uint8_t user[12] = {1, 0, 0xFE, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    it->SetBlob(MF_MT_USER_DATA, user, sizeof user);
    if (FAILED(hr = dec_->SetInputType(0, it.Get(), 0))) {
        status_ = "écoute : format AAC refusé";
        std::printf("[audio] SetInputType : 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }
    bool outOk = false;
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> ot;
        if (FAILED(dec_->GetOutputAvailableType(0, i, &ot))) break;
        GUID sub{};
        ot->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub == MFAudioFormat_PCM && MFGetAttributeUINT32(ot.Get(), MF_MT_AUDIO_BITS_PER_SAMPLE, 0) == 16 &&
            SUCCEEDED(dec_->SetOutputType(0, ot.Get(), 0))) { outOk = true; break; }
    }
    if (!outOk) { status_ = "écoute : sortie PCM indisponible"; return false; }
    dec_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (!playback) { status_ = "mesure"; return true; }

    // --- haut-parleurs par défaut (WASAPI partagé ; Windows convertit le format si besoin)
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
        FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) ||
        FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client_.GetAddressOf())))) {
        status_ = "écoute : aucune sortie audio";
        std::printf("[audio] %s\n", status_.c_str());
        return false;
    }
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = WORD(channels);
    wf.nSamplesPerSec = DWORD(rate);
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = WORD(channels * 2);
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
    hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                             AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                             4'000'000 /* 400 ms */, 0, &wf, nullptr);
    if (FAILED(hr) || FAILED(client_->GetBufferSize(&bufferFrames_)) || FAILED(client_->GetService(IID_PPV_ARGS(&render_)))) {
        status_ = "écoute : sortie audio refusée";
        std::printf("[audio] IAudioClient::Initialize : 0x%08lX\n", static_cast<unsigned long>(hr));
        client_.Reset();
        return false;
    }
    char b[96];
    std::snprintf(b, sizeof b, "écoute : AAC %d Hz, %d canal(aux)", rate, channels);
    status_ = b;
    std::printf("[audio] %s\n", status_.c_str());
    return true;
}

void AudioMonitor::decodeFrame(const uint8_t* f, size_t n) {
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateMemoryBuffer(DWORD(n), &buf))) return;
    BYTE* dst = nullptr;
    buf->Lock(&dst, nullptr, nullptr);
    std::memcpy(dst, f, n);
    buf->Unlock();
    buf->SetCurrentLength(DWORD(n));
    ComPtr<IMFSample> s;
    MFCreateSample(&s);
    s->AddBuffer(buf.Get());
    s->SetSampleTime(sampleTime_);
    const int64_t dur = 1024LL * 10'000'000 / rate_;
    s->SetSampleDuration(dur);
    sampleTime_ += dur;
    if (FAILED(dec_->ProcessInput(0, s.Get(), 0))) return;

    MFT_OUTPUT_STREAM_INFO info{};
    dec_->GetOutputStreamInfo(0, &info);
    const bool provides = info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES);
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER out{};
        ComPtr<IMFSample> os;
        if (!provides) {
            ComPtr<IMFMediaBuffer> ob;
            MFCreateMemoryBuffer(std::max<DWORD>(info.cbSize, 1024 * 2 * 8), &ob);
            MFCreateSample(&os);
            os->AddBuffer(ob.Get());
            out.pSample = os.Get();
        }
        DWORD st = 0;
        const HRESULT hr = dec_->ProcessOutput(0, 1, &out, &st);
        if (out.pEvents) out.pEvents->Release();
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr)) {
            if (provides && out.pSample) out.pSample->Release();
            break;
        }
        ComPtr<IMFMediaBuffer> pcm;
        if (SUCCEEDED(out.pSample->ConvertToContiguousBuffer(&pcm))) {
            BYTE* d = nullptr;
            DWORD len = 0;
            pcm->Lock(&d, nullptr, &len);
            int pk = 0;
            const int16_t* sm = reinterpret_cast<const int16_t*>(d);
            for (DWORD k = 0; k < len / 2; ++k) pk = std::max(pk, std::abs(int(sm[k])));
            peak_ = std::max(peak_, float(pk) / 32768.f);
            if (!muted && playback) play(d, len);
            if (onPcm) onPcm(reinterpret_cast<const int16_t*>(d), len / 2 / size_t(channels_), rate_, channels_);
            pcm->Unlock();
        }
        if (provides) out.pSample->Release();
    }
}

void AudioMonitor::play(const uint8_t* pcm, size_t bytes) {
    if (!client_ || !render_) return;
    const UINT32 frameBytes = UINT32(channels_ * 2);
    UINT32 frames = UINT32(bytes / frameBytes);
    UINT32 padding = 0;
    client_->GetCurrentPadding(&padding);
    // Au démarrage (ou après un trou), 80 ms de silence absorbent l'irrégularité d'arrivée des paquets.
    if (!primed_ || padding == 0) {
        const UINT32 lead = UINT32(rate_) * 80 / 1000;
        BYTE* d = nullptr;
        if (lead <= bufferFrames_ - padding && SUCCEEDED(render_->GetBuffer(lead, &d))) {
            render_->ReleaseBuffer(lead, AUDCLNT_BUFFERFLAGS_SILENT);
            padding += lead;
        }
        if (!primed_) { client_->Start(); primed_ = true; }
    }
    // Retard accumulé au-delà de 250 ms : on jette ce paquet pour revenir près du direct.
    if (padding > UINT32(rate_) / 4) return;
    frames = std::min(frames, bufferFrames_ - padding);
    BYTE* d = nullptr;
    if (frames && SUCCEEDED(render_->GetBuffer(frames, &d))) {
        std::memcpy(d, pcm, size_t(frames) * frameBytes);
        render_->ReleaseBuffer(frames, 0);
    }
}

}  // namespace zu
