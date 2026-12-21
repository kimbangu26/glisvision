// Mélangeur audio (maquette 06) : toutes les entrées (caméras, micro du PC, son du PC) mélangées à 48 kHz stéréo.
//
// Par voie : gain, passe-haut 80 Hz, noise gate, égaliseur 4 bandes, compresseur, fader, panoramique, mute, solo (PFL),
// décalage A/V, routage PROGRAM / casque. Bus PROGRAM : limiteur -1 dBFS, mesure de sonie (EBU R128 : M, S, I),
// encodage AAC (Media Foundation) pour l'enregistrement et le direct. Bus CASQUE : écoute sur la sortie Windows.
// Mode « Console fixe » (le son ne dépend pas de l'image) ou « Audio Follow Video » (les voies caméra suivent l'antenne).
// Tout tourne sur le fil principal de la régie, appelé une fois par image ; l'horloge est celle du PC.
#pragma once
#include <audioclient.h>
#include <mftransform.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace zu {

using Microsoft::WRL::ComPtr;

constexpr int kMixRate = 48000;
constexpr int kMixBlock = 480;   // 10 ms

struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z[2][2] = {};
    float run(int ch, float x) {
        const double y = b0 * x + z[ch][0];
        z[ch][0] = b1 * x - a1 * y + z[ch][1];
        z[ch][1] = b2 * x - a2 * y;
        return float(y);
    }
    void set(const Biquad& o) { b0 = o.b0; b1 = o.b1; b2 = o.b2; a1 = o.a1; a2 = o.a2; }
    double magDb(double f) const;
    static Biquad peak(double f, double q, double db);
    static Biquad lowShelf(double f, double db);
    static Biquad highShelf(double f, double db);
    static Biquad highPass(double f, double q);
};

struct ChannelSettings {
    float fader = 0;        // dB ; -60 et moins = coupé
    float gain = 0;         // dB, -20..+20
    bool mute = false, solo = false;
    float pan = 0;          // -1 (gauche) .. +1 (droite)
    bool hpf = true, gate = false;
    int delayMs = 0;        // décalage A/V : retard ajouté au son (0..500 ms)
    float eq[4] = {0, 0, 0, 0};   // dB à 100 Hz (plateau), 400 Hz, 2,5 kHz, 8 kHz (plateau)
    float compThr = 0;      // dB ; 0 = compresseur coupé
    float compRatio = 3;
    float compAtk = 10, compRel = 120;   // ms
    bool toPgm = true, toCasque = true;
    bool follow = false;    // n'est entendu que lorsque son image est à l'antenne (médias)
};
extern const double kEqFreq[4];

class MixerInput {
public:
    std::string id;          // « CAM1 », « MICRO », « PC »
    std::wstring label, kind;
    bool camera = false;
    ChannelSettings s;
    float meterDb = -90;     // après fader (ce qui part vers le PROGRAM)
    float inDb = -90;        // entrée, après gain
    float grDb = 0;          // réduction du compresseur
    bool present() const;    // de l'audio arrive
    int rate = 0, channels = 0;

private:
    friend class AudioMixer;
    void push(const float* interleaved, size_t frames, int rate, int channels);
    bool pull(float* lr, int frames);   // faux : rien (voie silencieuse)
    void updateFilters();

    std::deque<float> fifo_;   // stéréo entrelacé, 48 kHz
    bool primed_ = false;
    double rsPos_ = 0;         // rééchantillonnage linéaire
    float rsPrev_[2] = {0, 0};
    Biquad hpf_, eq_[4];
    float eqSet_[4] = {99, 99, 99, 99};
    bool hpfSet_ = false;
    float env_ = 0, gateEnv_ = 0, gateGain_ = 1;
    int gateHold_ = 0;
    float compGain_ = 1;
    float gNow_ = 0;           // gain appliqué (lissé)
    float afv_ = 1;
    int64_t lastPushMs_ = -100000;
};

class AacEncoder {
public:
    bool open(int rate, int channels, int bitrate);
    void close() { mft_.Reset(); }
    bool ok() const { return bool(mft_); }
    // PCM 16 bits entrelacé -> trames ADTS (une par 1024 échantillons)
    void encode(const int16_t* pcm, int frames, const std::function<void(const uint8_t*, size_t)>& out);

private:
    ComPtr<IMFTransform> mft_;
    int rate_ = 0, ch_ = 0;
    int64_t t_ = 0;
};

class Loudness {
public:
    void reset();
    void push(const float* lr, int frames);
    double momentary = -90, shortTerm = -90, integrated = -90;

private:
    Biquad k1_, k2_;
    bool init_ = false;
    std::vector<double> blk_;          // énergie de chaque bloc de 100 ms
    double acc_ = 0;
    int accN_ = 0;
    std::vector<double> gated_;        // blocs de 400 ms (recouvrement 75 %) pour l'intégrée
};

class AudioMixer {
public:
    AudioMixer();
    ~AudioMixer();
    bool afv = false;
    ChannelSettings pgm, casque;
    std::vector<std::unique_ptr<MixerInput>> inputs;

    MixerInput& input(const std::string& id, const std::wstring& label, const std::wstring& kind, bool camera);
    MixerInput* find(const std::string& id);
    void remove(const std::string& id);
    void push16(const std::string& id, const int16_t* pcm, size_t frames, int rate, int channels);
    void setOnAir(const std::string& camId) { onAir_ = camId; }

    void startDevices();   // micro et son du PC (WASAPI), sortie casque
    void stopDevices();
    void process();        // à chaque image : produit les blocs de 10 ms dus depuis l'appel précédent

    // Encodage AAC du PROGRAM (pendant l'enregistrement ou le direct)
    bool encode = false;
    std::function<void(const uint8_t* adts, size_t n, int64_t samplePos)> onAac;
    void resetEncodeClock();
    int64_t encodedSamples() const { return encSamples_; }

    // Mesures pour l'interface
    float pgmDb[2] = {-90, -90}, casqueDb[2] = {-90, -90};
    float limiterDb = 0;
    Loudness loud;
    int dropouts = 0;
    std::wstring status = L"son : en attente";
    std::wstring micName, pcName, casqueName;

    std::vector<std::string> save() const;
    void load(const std::vector<std::string>& lines);

private:
    void block();
    void pollCapture(ComPtr<IAudioClient>& c, ComPtr<IAudioCaptureClient>& cap, const char* id, int ch, bool f32);
    void writeCasque(const float* lr, int frames);
    bool openRender();
    bool openMic();
    bool openPcLoopback();

    std::string onAir_;
    int64_t t0_ = 0, produced_ = 0, freq_ = 1;
    ComPtr<IAudioClient> micClient_, pcClient_, outClient_;
    ComPtr<IAudioCaptureClient> micCap_, pcCap_;
    ComPtr<IAudioRenderClient> outRender_;
    UINT32 outFrames_ = 0;
    int micCh_ = 2, pcCh_ = 2;
    bool micF32_ = true, pcF32_ = false, outPrimed_ = false;
    float limGain_ = 1;
    AacEncoder aac_;
    std::vector<int16_t> encBuf_;
    int64_t encSamples_ = 0;
    std::vector<float> tmp_, mixP_, mixC_;
};

}  // namespace zu
