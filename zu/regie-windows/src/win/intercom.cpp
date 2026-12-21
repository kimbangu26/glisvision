#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include "intercom.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace zu {

namespace {
constexpr size_t kMix = Intercom::kRate * 4;   // 4 s de tampon circulaire
constexpr uint64_t kLead = Intercom::kRate * 120 / 1000;   // 120 ms d'avance contre la gigue du réseau

WAVEFORMATEX monoFormat() {
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 1;
    wf.nSamplesPerSec = Intercom::kRate;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 2;
    wf.nAvgBytesPerSec = Intercom::kRate * 2;
    return wf;
}

bool openClient(EDataFlow flow, ComPtr<IAudioClient>& client) {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return false;
    if (FAILED(en->GetDefaultAudioEndpoint(flow, eCommunications, &dev)) && FAILED(en->GetDefaultAudioEndpoint(flow, eConsole, &dev))) return false;
    if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())))) return false;
    WAVEFORMATEX wf = monoFormat();
    return SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                        2'000'000, 0, &wf, nullptr));
}

float peakOf(const int16_t* p, size_t n) {
    int m = 0;
    for (size_t i = 0; i < n; ++i) m = std::max(m, std::abs(int(p[i])));
    return float(m) / 32768.f;
}
}  // namespace

void Intercom::talk(bool on) {
    if (on == talking_) return;
    talking_ = on;
    if (on) {
        if (micThread_.joinable()) { micRun_ = false; micThread_.join(); }
        micRun_ = true;
        micThread_ = std::thread([this] { micLoop(); });
    } else {
        micRun_ = false;   // le fil se termine seul ; joint au prochain appui ou à l'arrêt
        micLevel_ = 0;
    }
}

void Intercom::micLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ComPtr<IAudioClient> client;
        ComPtr<IAudioCaptureClient> cap;
        if (!openClient(eCapture, client) || FAILED(client->GetService(IID_PPV_ARGS(&cap))) || FAILED(client->Start())) {
            micStatus_ = "micro : aucun micro utilisable";
        } else {
            micStatus_ = "micro : ouvert";
            std::vector<int16_t> acc;
            while (micRun_) {
                Sleep(10);
                UINT32 pk = 0;
                while (SUCCEEDED(cap->GetNextPacketSize(&pk)) && pk) {
                    BYTE* d = nullptr;
                    UINT32 frames = 0;
                    DWORD flags = 0;
                    if (FAILED(cap->GetBuffer(&d, &frames, &flags, nullptr, nullptr))) break;
                    const int16_t* s = reinterpret_cast<const int16_t*>(d);
                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) acc.insert(acc.end(), frames, 0);
                    else acc.insert(acc.end(), s, s + frames);
                    cap->ReleaseBuffer(frames);
                }
                constexpr size_t kChunk = kRate * 40 / 1000;
                while (acc.size() >= kChunk) {
                    micLevel_ = peakOf(acc.data(), kChunk);
                    if (onMic) onMic(acc.data(), kChunk);
                    acc.erase(acc.begin(), acc.begin() + kChunk);
                }
            }
            client->Stop();
            micStatus_ = "micro : prêt";
        }
    }
    CoUninitialize();
}

void Intercom::play(const std::string& src, const int16_t* p, size_t n) {
    if (!n) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (mix_.empty()) mix_.assign(kMix, 0);
        uint64_t& w = wpos_[src];
        if (w < readPos_ + kLead / 2 || w > readPos_ + kMix / 2) w = readPos_ + kLead;   // début de phrase ou retard : on recale
        for (size_t i = 0; i < n; ++i) mix_[size_t((w + i) % kMix)] += p[i];
        w += n;
    }
    if (!outRun_) {
        if (outThread_.joinable()) outThread_.join();
        outRun_ = true;
        outThread_ = std::thread([this] { outLoop(); });
    }
}

void Intercom::outLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        UINT32 bufFrames = 0;
        if (openClient(eRender, client) && SUCCEEDED(client->GetBufferSize(&bufFrames)) && SUCCEEDED(client->GetService(IID_PPV_ARGS(&render))) &&
            SUCCEEDED(client->Start())) {
            int idle = 0;
            while (outRun_) {
                Sleep(10);
                UINT32 pad = 0;
                if (FAILED(client->GetCurrentPadding(&pad))) break;
                const UINT32 target = kRate * 60 / 1000;   // ~60 ms dans la carte son
                if (pad >= target) continue;
                const UINT32 want = std::min(target - pad, bufFrames - pad);
                BYTE* d = nullptr;
                if (FAILED(render->GetBuffer(want, &d))) break;
                int16_t* o = reinterpret_cast<int16_t*>(d);
                bool any = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    for (UINT32 i = 0; i < want; ++i) {
                        int32_t& v = mix_[size_t((readPos_ + i) % kMix)];
                        o[i] = muted ? 0 : int16_t(std::clamp(v, -32768, 32767));
                        any = any || v != 0;
                        v = 0;
                    }
                    readPos_ += want;
                }
                outLevel_ = peakOf(o, want);
                render->ReleaseBuffer(want, 0);
                idle = any ? 0 : idle + 1;
                if (idle > 1000) break;   // 10 s de silence : on rend la carte son
            }
            client->Stop();
        }
    }
    outLevel_ = 0;
    outRun_ = false;
    CoUninitialize();
}

void Intercom::stop() {
    talking_ = false;
    micRun_ = false;
    outRun_ = false;
    if (micThread_.joinable()) micThread_.join();
    if (outThread_.joinable()) outThread_.join();
}

}  // namespace zu
