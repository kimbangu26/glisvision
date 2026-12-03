// Encodeur H.264 MATÉRIEL via Media Foundation (MFT asynchrone du pilote : NVENC, Quick Sync ou AMF).
// Entrée : textures NV12 D3D11 (aucune copie CPU). Sortie : unités Annex B.
#pragma once
#include <mftransform.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gpu.h"

namespace zu {

struct EncoderInfo {
    std::string name;
    std::string vendor;     // d'après l'attribut MFT_ENUM_HARDWARE_VENDOR_ID_Attribute
};

class MfH264Encoder {
public:
    using Output = std::function<void(const uint8_t* au, size_t n, int64_t pts90k, bool key)>;

    static std::vector<EncoderInfo> list();

    bool init(GpuContext& gpu, int width, int height, int fps, int bitrate, int encoderIndex, Output out);
    // Non bloquant : met la texture en file. Renvoie false si la file est pleine (image jetée).
    bool submit(ID3D11Texture2D* nv12, int64_t pts90k);
    void stop();
    ~MfH264Encoder() { stop(); }

    std::string name() const { return name_; }
    uint64_t framesIn() const { return framesIn_; }
    uint64_t framesOut() const { return framesOut_; }
    uint64_t dropped() const { return dropped_; }
    uint64_t bytesOut() const { return bytesOut_; }
    // Latence d'encodage moyenne (soumission -> sortie), en ms, sur la dernière seconde environ.
    double avgLatencyMs() const { return avgLatencyMs_.load(); }

private:
    struct Pending {
        ComPtr<IMFSample> sample;
        int64_t pts90k;
        LARGE_INTEGER submitted;
    };
    void loop();
    bool processOutput();

    ComPtr<IMFTransform> mft_;
    ComPtr<IMFMediaEventGenerator> events_;
    Output out_;
    std::string name_;
    int width_ = 0, height_ = 0, fps_ = 30;
    bool providesSamples_ = false;
    DWORD outBufferSize_ = 0;

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Pending> queue_;
    std::deque<std::pair<int64_t, LARGE_INTEGER>> inFlight_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> framesIn_{0}, framesOut_{0}, dropped_{0}, bytesOut_{0};
    std::atomic<double> avgLatencyMs_{0};
    LARGE_INTEGER freq_{};
};

}  // namespace zu
