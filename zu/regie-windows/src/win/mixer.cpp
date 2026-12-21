#include "mixer.h"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace zu {

const double kEqFreq[4] = {100, 400, 2500, 8000};

namespace {
constexpr double kPi = 3.14159265358979323846;
inline float dbToLin(float db) { return db <= -60.f ? 0.f : std::pow(10.f, db / 20.f); }
inline float linToDb(float v) { return v > 1e-6f ? 20.f * std::log10(v) : -90.f; }
int64_t nowMs() { return int64_t(GetTickCount64()); }

// --- capture du son du PC sans celui de la régie (Windows 10 2004 et plus) : « process loopback »
enum ZuActType { ZuActDefault = 0, ZuActProcessLoopback = 1 };
enum ZuLoopMode { ZuLoopInclude = 0, ZuLoopExclude = 1 };
struct ZuLoopParams { DWORD pid; ZuLoopMode mode; };
struct ZuActParams { ZuActType type; ZuLoopParams loop; };
const IID kIID_IAgileObject = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};

class ActivateHandler : public IActivateAudioInterfaceCompletionHandler {
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HRESULT result = E_FAIL;
    ComPtr<IAudioClient> client;
    ~ActivateHandler() { CloseHandle(done); }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** p) override {
        if (iid == IID_IUnknown || iid == __uuidof(IActivateAudioInterfaceCompletionHandler) || iid == kIID_IAgileObject) {
            *p = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        HRESULT hr = E_FAIL;
        IUnknown* unk = nullptr;
        if (SUCCEEDED(op->GetActivateResult(&hr, &unk)) && SUCCEEDED(hr) && unk) {
            unk->QueryInterface(IID_PPV_ARGS(&client));
            unk->Release();
        }
        result = client ? S_OK : (FAILED(hr) ? hr : E_FAIL);
        SetEvent(done);
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
};

const PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
std::wstring deviceName(IMMDevice* d) {
    ComPtr<IPropertyStore> ps;
    PROPVARIANT v;
    PropVariantInit(&v);
    std::wstring s;
    if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && SUCCEEDED(ps->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR) s = v.pwszVal;
    PropVariantClear(&v);
    return s;
}

WAVEFORMATEX pcmFormat(int ch, bool f32) {
    WAVEFORMATEX wf{};
    wf.wFormatTag = f32 ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    wf.nChannels = WORD(ch);
    wf.nSamplesPerSec = kMixRate;
    wf.wBitsPerSample = f32 ? 32 : 16;
    wf.nBlockAlign = WORD(ch * wf.wBitsPerSample / 8);
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
    return wf;
}
}  // namespace

// ---------------------------------------------------------------- filtres (RBJ)

Biquad Biquad::peak(double f, double q, double db) {
    const double A = std::pow(10, db / 40), w = 2 * kPi * f / kMixRate, al = std::sin(w) / (2 * q), c = std::cos(w);
    const double a0 = 1 + al / A;
    Biquad b;
    b.b0 = (1 + al * A) / a0; b.b1 = -2 * c / a0; b.b2 = (1 - al * A) / a0;
    b.a1 = -2 * c / a0; b.a2 = (1 - al / A) / a0;
    return b;
}
Biquad Biquad::lowShelf(double f, double db) {
    const double A = std::pow(10, db / 40), w = 2 * kPi * f / kMixRate, c = std::cos(w), al = std::sin(w) / 2 * std::sqrt(2.0), sa = 2 * std::sqrt(A) * al;
    const double a0 = (A + 1) + (A - 1) * c + sa;
    Biquad b;
    b.b0 = A * ((A + 1) - (A - 1) * c + sa) / a0; b.b1 = 2 * A * ((A - 1) - (A + 1) * c) / a0; b.b2 = A * ((A + 1) - (A - 1) * c - sa) / a0;
    b.a1 = -2 * ((A - 1) + (A + 1) * c) / a0; b.a2 = ((A + 1) + (A - 1) * c - sa) / a0;
    return b;
}
Biquad Biquad::highShelf(double f, double db) {
    const double A = std::pow(10, db / 40), w = 2 * kPi * f / kMixRate, c = std::cos(w), al = std::sin(w) / 2 * std::sqrt(2.0), sa = 2 * std::sqrt(A) * al;
    const double a0 = (A + 1) - (A - 1) * c + sa;
    Biquad b;
    b.b0 = A * ((A + 1) + (A - 1) * c + sa) / a0; b.b1 = -2 * A * ((A - 1) + (A + 1) * c) / a0; b.b2 = A * ((A + 1) + (A - 1) * c - sa) / a0;
    b.a1 = 2 * ((A - 1) - (A + 1) * c) / a0; b.a2 = ((A + 1) - (A - 1) * c - sa) / a0;
    return b;
}
Biquad Biquad::highPass(double f, double q) {
    const double w = 2 * kPi * f / kMixRate, c = std::cos(w), al = std::sin(w) / (2 * q), a0 = 1 + al;
    Biquad b;
    b.b0 = (1 + c) / 2 / a0; b.b1 = -(1 + c) / a0; b.b2 = (1 + c) / 2 / a0;
    b.a1 = -2 * c / a0; b.a2 = (1 - al) / a0;
    return b;
}
double Biquad::magDb(double f) const {
    const double w = 2 * kPi * f / kMixRate;
    const double cr = std::cos(w), ci = -std::sin(w), c2r = std::cos(2 * w), c2i = -std::sin(2 * w);
    const double nr = b0 + b1 * cr + b2 * c2r, ni = b1 * ci + b2 * c2i;
    const double dr = 1 + a1 * cr + a2 * c2r, di = a1 * ci + a2 * c2i;
    return 10 * std::log10((nr * nr + ni * ni) / (dr * dr + di * di) + 1e-12);
}

// ---------------------------------------------------------------- voie

bool MixerInput::present() const { return nowMs() - lastPushMs_ < 1500; }

void MixerInput::push(const float* in, size_t frames, int r, int ch) {
    rate = r;
    channels = ch;
    lastPushMs_ = nowMs();
    auto sample = [&](size_t i, int c) { return in[i * size_t(ch) + size_t(ch > 1 ? c : 0)]; };
    if (r == kMixRate) {
        for (size_t i = 0; i < frames; ++i) { fifo_.push_back(sample(i, 0)); fifo_.push_back(sample(i, 1)); }
    } else if (r > 0) {
        const double step = double(r) / kMixRate;
        for (; rsPos_ < double(frames); rsPos_ += step) {
            const int64_t i = int64_t(std::floor(rsPos_));
            const float t = float(rsPos_ - double(i));
            for (int c = 0; c < 2; ++c) {
                const float a = i < 0 ? rsPrev_[c] : sample(size_t(i), c);
                const float b = sample(size_t(i + 1 < int64_t(frames) ? i + 1 : frames - 1), c);
                fifo_.push_back(a + (b - a) * t);
            }
        }
        rsPos_ -= double(frames);
        if (frames) { rsPrev_[0] = sample(frames - 1, 0); rsPrev_[1] = sample(frames - 1, 1); }
    }
    // dérive d'horloge ou rafale : au-delà de 250 ms d'avance sur la cible, on revient à la cible
    const size_t target = size_t(kMixRate) * size_t(60 + s.delayMs) / 1000 * 2;
    if (fifo_.size() > target + size_t(kMixRate) / 4 * 2) fifo_.erase(fifo_.begin(), fifo_.end() - std::ptrdiff_t(target));
}

bool MixerInput::pull(float* lr, int frames) {
    const size_t need = size_t(frames) * 2;
    const size_t target = size_t(kMixRate) * size_t(60 + s.delayMs) / 1000 * 2;
    if (!primed_) {
        if (fifo_.size() < target + need) { std::fill(lr, lr + need, 0.f); return false; }
        primed_ = true;
    }
    if (fifo_.size() < need) {   // trou : silence, puis on attend de nouveau la réserve
        primed_ = false;
        std::fill(lr, lr + need, 0.f);
        return false;
    }
    std::copy(fifo_.begin(), fifo_.begin() + std::ptrdiff_t(need), lr);
    fifo_.erase(fifo_.begin(), fifo_.begin() + std::ptrdiff_t(need));
    return true;
}

void MixerInput::updateFilters() {
    if (!hpfSet_) { hpf_.set(Biquad::highPass(80, 0.707)); hpfSet_ = true; }
    for (int b = 0; b < 4; ++b) {
        if (eqSet_[b] == s.eq[b]) continue;
        eqSet_[b] = s.eq[b];
        eq_[b].set(b == 0 ? Biquad::lowShelf(kEqFreq[0], s.eq[0]) : b == 3 ? Biquad::highShelf(kEqFreq[3], s.eq[3]) : Biquad::peak(kEqFreq[b], 1.0, s.eq[b]));
    }
}

// ---------------------------------------------------------------- AAC (Media Foundation)

bool AacEncoder::open(int rate, int ch, int bitrate) {
    close();
    rate_ = rate;
    ch_ = ch;
    t_ = 0;
    MFT_REGISTER_TYPE_INFO out{MFMediaType_Audio, MFAudioFormat_AAC};
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &out, &acts, &n)) || !n) return false;
    HRESULT hr = acts[0]->ActivateObject(IID_PPV_ARGS(&mft_));
    for (UINT32 i = 0; i < n; ++i) acts[i]->Release();
    CoTaskMemFree(acts);
    if (FAILED(hr)) return false;
    ComPtr<IMFMediaType> ot, it;
    MFCreateMediaType(&ot);
    ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    ot->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    ot->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    ot->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, UINT32(rate));
    ot->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, UINT32(ch));
    ot->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, UINT32(bitrate / 8));
    ot->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    if (FAILED(hr = mft_->SetOutputType(0, ot.Get(), 0))) { std::printf("[son] AAC sortie refusée 0x%08lX\n", static_cast<unsigned long>(hr)); mft_.Reset(); return false; }
    MFCreateMediaType(&it);
    it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    it->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    it->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    it->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, UINT32(rate));
    it->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, UINT32(ch));
    it->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, UINT32(ch * 2));
    it->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, UINT32(rate * ch * 2));
    if (FAILED(hr = mft_->SetInputType(0, it.Get(), 0))) { std::printf("[son] AAC entrée refusée 0x%08lX\n", static_cast<unsigned long>(hr)); mft_.Reset(); return false; }
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    return true;
}

void AacEncoder::encode(const int16_t* pcm, int frames, const std::function<void(const uint8_t*, size_t)>& out) {
    if (!mft_) return;
    const DWORD bytes = DWORD(frames * ch_ * 2);
    ComPtr<IMFMediaBuffer> buf;
    MFCreateMemoryBuffer(bytes, &buf);
    BYTE* d = nullptr;
    buf->Lock(&d, nullptr, nullptr);
    std::memcpy(d, pcm, bytes);
    buf->Unlock();
    buf->SetCurrentLength(bytes);
    ComPtr<IMFSample> s;
    MFCreateSample(&s);
    s->AddBuffer(buf.Get());
    s->SetSampleTime(t_ * 10'000'000 / rate_);
    s->SetSampleDuration(int64_t(frames) * 10'000'000 / rate_);
    t_ += frames;
    if (FAILED(mft_->ProcessInput(0, s.Get(), 0))) return;
    MFT_OUTPUT_STREAM_INFO info{};
    mft_->GetOutputStreamInfo(0, &info);
    for (;;) {
        ComPtr<IMFMediaBuffer> ob;
        ComPtr<IMFSample> os;
        MFCreateMemoryBuffer(std::max<DWORD>(info.cbSize, 8192), &ob);
        MFCreateSample(&os);
        os->AddBuffer(ob.Get());
        MFT_OUTPUT_DATA_BUFFER o{};
        o.pSample = os.Get();
        DWORD st = 0;
        const HRESULT hr = mft_->ProcessOutput(0, 1, &o, &st);
        if (o.pEvents) o.pEvents->Release();
        if (FAILED(hr)) break;
        BYTE* p = nullptr;
        DWORD len = 0;
        ob->Lock(&p, nullptr, &len);
        if (len) {
            // en-tête ADTS : AAC-LC, fréquence et canaux de la sortie
            static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000};
            int fi = 3;
            for (int k = 0; k < 12; ++k) if (rates[k] == rate_) fi = k;
            const size_t L = len + 7;
            std::vector<uint8_t> a(L);
            a[0] = 0xFF; a[1] = 0xF1;
            a[2] = uint8_t((1 << 6) | (fi << 2) | ((ch_ >> 2) & 1));
            a[3] = uint8_t(((ch_ & 3) << 6) | ((L >> 11) & 3));
            a[4] = uint8_t((L >> 3) & 0xFF);
            a[5] = uint8_t(((L & 7) << 5) | 0x1F);
            a[6] = 0xFC;
            std::memcpy(a.data() + 7, p, len);
            out(a.data(), a.size());
        }
        ob->Unlock();
    }
}

// ---------------------------------------------------------------- sonie (EBU R128 / BS.1770)

void Loudness::reset() {
    blk_.clear();
    gated_.clear();
    acc_ = 0;
    accN_ = 0;
    momentary = shortTerm = integrated = -90;
    k1_ = Biquad{};
    k2_ = Biquad{};
    k1_.b0 = 1.53512485958697; k1_.b1 = -2.69169618940638; k1_.b2 = 1.19839281085285; k1_.a1 = -1.69065929318241; k1_.a2 = 0.73248077421585;
    k2_.b0 = 1; k2_.b1 = -2; k2_.b2 = 1; k2_.a1 = -1.99004745483398; k2_.a2 = 0.99007225036621;
    init_ = true;
}

void Loudness::push(const float* lr, int frames) {
    if (!init_) reset();
    for (int i = 0; i < frames; ++i) {
        for (int c = 0; c < 2; ++c) {
            const double y = k2_.run(c, k1_.run(c, lr[i * 2 + c]));
            acc_ += y * y;
        }
        if (++accN_ == kMixRate / 10) {   // bloc de 100 ms
            blk_.push_back(acc_ / accN_);
            acc_ = 0;
            accN_ = 0;
            auto lufs = [](double ms) { return ms > 1e-12 ? -0.691 + 10 * std::log10(ms) : -90.0; };
            auto mean = [&](size_t n) { double s = 0; for (size_t k = blk_.size() - n; k < blk_.size(); ++k) s += blk_[k]; return s / double(n); };
            if (blk_.size() >= 4) {
                const double m = mean(4);
                momentary = lufs(m);
                if (momentary > -70) gated_.push_back(m);
            }
            if (blk_.size() >= 30) shortTerm = lufs(mean(30));
            if (blk_.size() > 40) blk_.erase(blk_.begin(), blk_.end() - 30);
            if (!gated_.empty() && gated_.size() % 5 == 0) {
                double s = 0;
                for (double v : gated_) s += v;
                const double rel = lufs(s / double(gated_.size())) - 10;
                double s2 = 0;
                size_t n2 = 0;
                for (double v : gated_) if (lufs(v) > rel) { s2 += v; ++n2; }
                integrated = n2 ? lufs(s2 / double(n2)) : -90;
            }
        }
    }
}

// ---------------------------------------------------------------- mélangeur

AudioMixer::AudioMixer() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    freq_ = f.QuadPart;
    casque.toPgm = false;
    loud.reset();
}
AudioMixer::~AudioMixer() { stopDevices(); }

MixerInput& AudioMixer::input(const std::string& id, const std::wstring& label, const std::wstring& kind, bool camera) {
    if (MixerInput* m = find(id)) { m->label = label; m->kind = kind; return *m; }
    auto m = std::make_unique<MixerInput>();
    m->id = id;
    m->label = label;
    m->kind = kind;
    m->camera = camera;
    inputs.push_back(std::move(m));
    return *inputs.back();
}
MixerInput* AudioMixer::find(const std::string& id) {
    for (auto& m : inputs) if (m->id == id) return m.get();
    return nullptr;
}
void AudioMixer::remove(const std::string& id) {
    inputs.erase(std::remove_if(inputs.begin(), inputs.end(), [&](auto& m) { return m->id == id; }), inputs.end());
}

void AudioMixer::push16(const std::string& id, const int16_t* pcm, size_t frames, int rate, int ch) {
    MixerInput* m = find(id);
    if (!m || !ch) return;
    tmp_.resize(frames * size_t(ch));
    for (size_t i = 0; i < tmp_.size(); ++i) tmp_[i] = pcm[i] / 32768.f;
    m->push(tmp_.data(), frames, rate, ch);
}

bool AudioMixer::openRender() {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) || FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) ||
        FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(outClient_.GetAddressOf()))))
        return false;
    casqueName = deviceName(dev.Get());
    WAVEFORMATEX wf = pcmFormat(2, true);
    if (FAILED(outClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 4'000'000, 0, &wf, nullptr)) ||
        FAILED(outClient_->GetBufferSize(&outFrames_)) || FAILED(outClient_->GetService(IID_PPV_ARGS(&outRender_)))) {
        outClient_.Reset();
        return false;
    }
    return true;
}

bool AudioMixer::openMic() {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) || FAILED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev)) ||
        FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(micClient_.GetAddressOf()))))
        return false;
    micName = deviceName(dev.Get());
    WAVEFORMATEX wf = pcmFormat(2, true);
    micCh_ = 2;
    micF32_ = true;
    if (FAILED(micClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 2'000'000, 0, &wf, nullptr)) ||
        FAILED(micClient_->GetService(IID_PPV_ARGS(&micCap_))) || FAILED(micClient_->Start())) {
        micClient_.Reset();
        micCap_.Reset();
        return false;
    }
    return true;
}

bool AudioMixer::openPcLoopback() {
    using ActivateFn = HRESULT(WINAPI*)(LPCWSTR, REFIID, PROPVARIANT*, IActivateAudioInterfaceCompletionHandler*, IActivateAudioInterfaceAsyncOperation**);
    HMODULE mod = LoadLibraryW(L"Mmdevapi.dll");
    auto activate = mod ? reinterpret_cast<ActivateFn>(GetProcAddress(mod, "ActivateAudioInterfaceAsync")) : nullptr;
    if (!activate) return false;
    ZuActParams params{ZuActProcessLoopback, {GetCurrentProcessId(), ZuLoopExclude}};   // tout le PC sauf la régie elle-même
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof params;
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    auto* h = new ActivateHandler();
    IActivateAudioInterfaceAsyncOperation* op = nullptr;
    HRESULT hr = activate(L"VAD\\Process_Loopback", __uuidof(IAudioClient), &pv, h, &op);
    if (SUCCEEDED(hr)) {
        WaitForSingleObject(h->done, 3000);
        hr = h->result;
        pcClient_ = h->client;
    }
    if (op) op->Release();
    h->Release();
    if (FAILED(hr) || !pcClient_) { pcClient_.Reset(); return false; }
    WAVEFORMATEX wf = pcmFormat(2, false);
    pcCh_ = 2;
    pcF32_ = false;
    hr = pcClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, 2'000'000, 0, &wf, nullptr);
    if (FAILED(hr) || FAILED(pcClient_->GetService(IID_PPV_ARGS(&pcCap_))) || FAILED(pcClient_->Start())) {
        std::printf("[son] capture du son du PC : 0x%08lX\n", static_cast<unsigned long>(hr));
        pcClient_.Reset();
        pcCap_.Reset();
        return false;
    }
    pcName = L"son de Windows (sauf Zu)";
    return true;
}

void AudioMixer::startDevices() {
    const bool r = openRender(), m = openMic(), p = openPcLoopback();
    if (m) input("MICRO", L"MICRO PC", L"micro Windows", false).s.mute = true;   // jamais ouvert sans le vouloir
    if (p) { MixerInput& pc = input("PC", L"PC SON", L"WASAPI", false); pc.s.mute = true; pc.s.toCasque = false; }
    std::printf("[son] casque : %s · micro : %s · son du PC : %s\n", r ? "ok" : "absent", m ? "ok" : "absent", p ? "ok" : "absent");
    status = r ? L"casque : " + casqueName : L"aucune sortie casque";
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    t0_ = t.QuadPart;
    produced_ = 0;
}

void AudioMixer::stopDevices() {
    if (micClient_) micClient_->Stop();
    if (pcClient_) pcClient_->Stop();
    if (outClient_) outClient_->Stop();
    micCap_.Reset(); micClient_.Reset();
    pcCap_.Reset(); pcClient_.Reset();
    outRender_.Reset(); outClient_.Reset();
}

void AudioMixer::pollCapture(ComPtr<IAudioClient>& c, ComPtr<IAudioCaptureClient>& cap, const char* id, int ch, bool f32) {
    if (!cap) return;
    MixerInput* m = find(id);
    UINT32 pk = 0;
    for (int guard = 0; guard < 64 && SUCCEEDED(cap->GetNextPacketSize(&pk)) && pk; ++guard) {
        BYTE* d = nullptr;
        UINT32 n = 0;
        DWORD flags = 0;
        if (FAILED(cap->GetBuffer(&d, &n, &flags, nullptr, nullptr))) break;
        if (m && n) {
            tmp_.resize(size_t(n) * size_t(ch));
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) std::fill(tmp_.begin(), tmp_.end(), 0.f);
            else if (f32) std::memcpy(tmp_.data(), d, tmp_.size() * 4);
            else for (size_t i = 0; i < tmp_.size(); ++i) tmp_[i] = reinterpret_cast<const int16_t*>(d)[i] / 32768.f;
            m->push(tmp_.data(), n, kMixRate, ch);
        }
        cap->ReleaseBuffer(n);
    }
    (void)c;
}

void AudioMixer::writeCasque(const float* lr, int frames) {
    if (!outRender_) return;
    UINT32 pad = 0;
    outClient_->GetCurrentPadding(&pad);
    if (!outPrimed_ || pad == 0) {   // départ ou trou : 60 ms de réserve
        const UINT32 lead = kMixRate * 60 / 1000;
        BYTE* d = nullptr;
        if (lead <= outFrames_ - pad && SUCCEEDED(outRender_->GetBuffer(lead, &d))) { outRender_->ReleaseBuffer(lead, AUDCLNT_BUFFERFLAGS_SILENT); pad += lead; }
        if (!outPrimed_) { outClient_->Start(); outPrimed_ = true; }
    }
    if (pad > UINT32(kMixRate) / 4) return;   // plus de 250 ms d'avance : on saute ce bloc
    const UINT32 n = std::min<UINT32>(UINT32(frames), outFrames_ - pad);
    BYTE* d = nullptr;
    if (n && SUCCEEDED(outRender_->GetBuffer(n, &d))) {
        std::memcpy(d, lr, size_t(n) * 8);
        outRender_->ReleaseBuffer(n, 0);
    }
}

void AudioMixer::resetEncodeClock() {
    aac_.close();
    encBuf_.clear();
    encSamples_ = 0;
    loud.reset();
}

void AudioMixer::process() {
    pollCapture(micClient_, micCap_, "MICRO", micCh_, micF32_);
    pollCapture(pcClient_, pcCap_, "PC", pcCh_, pcF32_);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    const int64_t due = (t.QuadPart - t0_) * kMixRate / freq_;
    if (due - produced_ > kMixRate / 5) {   // la régie a bloqué plus de 200 ms : on rattrape sans tout rejouer
        produced_ = due - kMixBlock;
        ++dropouts;
    }
    while (produced_ + kMixBlock <= due) {
        block();
        produced_ += kMixBlock;
    }
}

void AudioMixer::block() {
    const int N = kMixBlock;
    mixP_.assign(size_t(N) * 2, 0.f);
    mixC_.assign(size_t(N) * 2, 0.f);
    std::vector<float> pfl(size_t(N) * 2, 0.f);
    std::vector<float> buf(size_t(N) * 2);
    bool anySolo = false;
    for (auto& m : inputs) anySolo |= m->s.solo;
    const float blockDecay = 0.25f;   // vumètres : 25 dB/s
    for (auto& mp : inputs) {
        MixerInput& m = *mp;
        m.updateFilters();
        const bool got = m.pull(buf.data(), N);
        const float afvT = ((afv && m.camera) || m.s.follow) ? (m.id == onAir_ ? 1.f : 0.f) : 1.f;
        const float target = (m.s.mute ? 0.f : dbToLin(m.s.fader)) * afvT;
        const float gIn = std::pow(10.f, m.s.gain / 20.f);
        const float pl = std::cos((m.s.pan + 1) * float(kPi) / 4) * 1.41421356f, pr = std::sin((m.s.pan + 1) * float(kPi) / 4) * 1.41421356f;
        const float atk = std::exp(-1.f / (kMixRate * std::max(1.f, m.s.compAtk) / 1000.f));
        const float rel = std::exp(-1.f / (kMixRate * std::max(5.f, m.s.compRel) / 1000.f));
        float pkIn = 0, pkOut = 0, maxGr = 0;
        for (int i = 0; i < N; ++i) {
            float l = buf[size_t(i) * 2] * gIn, r = buf[size_t(i) * 2 + 1] * gIn;
            if (m.s.hpf) { l = m.hpf_.run(0, l); r = m.hpf_.run(1, r); }
            for (int b = 0; b < 4; ++b) if (m.s.eq[b] != 0) { l = m.eq_[b].run(0, l); r = m.eq_[b].run(1, r); }
            const float lv = std::max(std::fabs(l), std::fabs(r));
            pkIn = std::max(pkIn, lv);
            if (m.s.gate) {   // noise gate : -45 dBFS, maintien 200 ms
                m.gateEnv_ = lv > m.gateEnv_ ? lv : m.gateEnv_ * 0.9995f;
                if (m.gateEnv_ > 0.0056f) m.gateHold_ = kMixRate / 5;
                const float gt = m.gateHold_ > 0 ? 1.f : 0.f;
                if (m.gateHold_ > 0) --m.gateHold_;
                m.gateGain_ += (gt - m.gateGain_) * (gt > m.gateGain_ ? 0.01f : 0.0005f);
                l *= m.gateGain_;
                r *= m.gateGain_;
            }
            if (m.s.compThr < 0) {   // compresseur (détection crête, stéréo lié)
                m.env_ = lv > m.env_ ? atk * m.env_ + (1 - atk) * lv : rel * m.env_ + (1 - rel) * lv;
                const float over = linToDb(m.env_) - m.s.compThr;
                const float gr = over > 0 ? over * (1 - 1 / std::max(1.f, m.s.compRatio)) : 0;
                maxGr = std::max(maxGr, gr);
                const float g = std::pow(10.f, -gr / 20.f);
                l *= g;
                r *= g;
            }
            m.gNow_ += (target - m.gNow_) * 0.002f;   // ~10 ms : pas de clic au mute / changement de caméra
            const float ol = l * m.gNow_ * pl, orr = r * m.gNow_ * pr;
            pkOut = std::max(pkOut, std::max(std::fabs(ol), std::fabs(orr)));
            if (m.s.toPgm) { mixP_[size_t(i) * 2] += ol; mixP_[size_t(i) * 2 + 1] += orr; }
            if (m.s.toCasque) { mixC_[size_t(i) * 2] += ol; mixC_[size_t(i) * 2 + 1] += orr; }
            if (m.s.solo) { pfl[size_t(i) * 2] += l * pl; pfl[size_t(i) * 2 + 1] += r * pr; }
        }
        (void)got;
        m.grDb = std::max(maxGr, m.grDb - blockDecay * 4);
        m.inDb = std::max(linToDb(pkIn), m.inDb - blockDecay);
        m.meterDb = std::max(linToDb(pkOut), m.meterDb - blockDecay);
    }
    // bus PROGRAM : fader, limiteur -1 dBFS, mesures, AAC
    const float gp = pgm.mute ? 0.f : dbToLin(pgm.fader);
    const float ceil = 0.891f;
    float pk[2] = {0, 0}, minLim = 1;
    for (int i = 0; i < N; ++i) {
        float l = mixP_[size_t(i) * 2] * gp, r = mixP_[size_t(i) * 2 + 1] * gp;
        const float p = std::max(std::fabs(l), std::fabs(r)) * limGain_;
        if (p > ceil) limGain_ = ceil / std::max(std::fabs(l), std::fabs(r));
        else limGain_ = std::min(1.f, limGain_ + (1 - limGain_) * 0.0002f);
        minLim = std::min(minLim, limGain_);
        l *= limGain_;
        r *= limGain_;
        mixP_[size_t(i) * 2] = l;
        mixP_[size_t(i) * 2 + 1] = r;
        pk[0] = std::max(pk[0], std::fabs(l));
        pk[1] = std::max(pk[1], std::fabs(r));
    }
    limiterDb = linToDb(minLim);
    for (int c = 0; c < 2; ++c) pgmDb[c] = std::max(linToDb(pk[c]), pgmDb[c] - blockDecay);
    loud.push(mixP_.data(), N);
    if (encode) {
        if (!aac_.ok() && !aac_.open(kMixRate, 2, 128000)) { encode = false; status = L"encodeur AAC indisponible"; }
        for (int i = 0; i < N * 2; ++i) encBuf_.push_back(int16_t(std::clamp(mixP_[size_t(i)], -1.f, 1.f) * 32767.f));
        aac_.encode(encBuf_.data(), N, [&](const uint8_t* a, size_t n) {
            if (onAac) onAac(a, n, encSamples_);
            encSamples_ += 1024;
        });
        encBuf_.clear();
    }
    // bus CASQUE : PFL si une voie est en solo, sinon le mélange casque
    const float gc = casque.mute ? 0.f : dbToLin(casque.fader);
    float pc[2] = {0, 0};
    const std::vector<float>& src = anySolo ? pfl : mixC_;
    for (int i = 0; i < N * 2; ++i) {
        mixC_[size_t(i)] = std::clamp(src[size_t(i)] * gc, -1.f, 1.f);
        pc[i & 1] = std::max(pc[i & 1], std::fabs(mixC_[size_t(i)]));
    }
    for (int c = 0; c < 2; ++c) casqueDb[c] = std::max(linToDb(pc[c]), casqueDb[c] - blockDecay);
    writeCasque(mixC_.data(), N);
}

// ---------------------------------------------------------------- réglages du projet

std::vector<std::string> AudioMixer::save() const {
    std::vector<std::string> out;
    auto ser = [](const ChannelSettings& s) {
        char b[256];
        std::snprintf(b, sizeof b, "%.1f|%.1f|%d|%.2f|%d|%d|%d|%.1f,%.1f,%.1f,%.1f|%.0f|%.1f|%.0f|%.0f|%d|%d|%d", s.fader, s.gain, s.mute ? 1 : 0, s.pan, s.hpf ? 1 : 0,
                      s.gate ? 1 : 0, s.delayMs, s.eq[0], s.eq[1], s.eq[2], s.eq[3], s.compThr, s.compRatio, s.compAtk, s.compRel, s.toPgm ? 1 : 0, s.toCasque ? 1 : 0, s.follow ? 1 : 0);
        return std::string(b);
    };
    out.push_back(std::string("mix_mode=") + (afv ? "afv" : "console"));
    out.push_back("mix_pgm=" + ser(pgm));
    out.push_back("mix_casque=" + ser(casque));
    for (auto& m : inputs) out.push_back("voie=" + m->id + "|" + ser(m->s));
    return out;
}

void AudioMixer::load(const std::vector<std::string>& lines) {
    auto parse = [](const std::string& v, ChannelSettings& s) {
        std::vector<std::string> p;
        std::stringstream ss(v);
        for (std::string x; std::getline(ss, x, '|');) p.push_back(x);
        if (p.size() < 14) return;
        auto f = [&](size_t i) { return float(std::atof(p[i].c_str())); };
        s.fader = f(0); s.gain = f(1); s.mute = p[2] == "1"; s.pan = f(3); s.hpf = p[4] == "1"; s.gate = p[5] == "1";
        s.delayMs = std::atoi(p[6].c_str());
        std::sscanf(p[7].c_str(), "%f,%f,%f,%f", &s.eq[0], &s.eq[1], &s.eq[2], &s.eq[3]);
        s.compThr = f(8); s.compRatio = f(9); s.compAtk = f(10); s.compRel = f(11); s.toPgm = p[12] == "1"; s.toCasque = p[13] == "1";
        if (p.size() > 14) s.follow = p[14] == "1";
        (void)p;
    };
    for (auto& l : lines) {
        const auto eq = l.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = l.substr(0, eq), v = l.substr(eq + 1);
        if (k == "mix_mode") afv = v == "afv";
        else if (k == "mix_pgm") parse(v, pgm);
        else if (k == "mix_casque") parse(v, casque);
        else if (k == "voie") {
            const auto bar = v.find('|');
            if (bar == std::string::npos) continue;
            const std::string id = v.substr(0, bar);
            MixerInput* m = find(id);
            if (!m) {
                const bool cam = id.rfind("CAM", 0) == 0;
                m = &input(id, std::wstring(id.begin(), id.end()), cam ? L"AAC" : L"", cam);
            }
            parse(v.substr(bar + 1), m->s);
        }
    }
}

}  // namespace zu
