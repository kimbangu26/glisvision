// Sources vidéo du spike : caméras SRT (Zu Camera) et fichiers TS rejoués en temps réel.
// Chaque source a son propre fil : réception -> démultiplexage -> décodage GPU -> « dernière image ».
// Une source lente ou perdue ne bloque ni les autres ni le compositeur (invariant I-2).
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../common/h264.h"
#include "../common/ts.h"
#include "mf_decoder.h"

namespace zu {

struct SourceStats {
    double decodeFps = 0;
    double inputMbps = 0;
    double avgDecodeMs = 0;       // temps CPU mur d'un appel decode() (soumission GPU comprise)
    uint64_t framesDecoded = 0;
    uint64_t decodeErrors = 0;
    uint64_t ccErrors = 0;
    uint64_t droppedPes = 0;
    int width = 0, height = 0;
    bool connected = false;
    // Retard pris AVANT la régie (téléphone + réseau + SRT) : (heure d'arrivée − PTS) − minimum observé.
    // Le minimum sert de référence ; une hausse durable veut dire que les images arrivent de plus en plus tard.
    double arrivalLagMs = -1;     // moyenne sur la dernière seconde (−1 : aucune image)
    double arrivalLagMaxMs = -1;  // maximum sur la dernière seconde
    std::string transport;        // statistiques SRT (RTT, pertes) le cas échéant
};

class Source {
public:
    explicit Source(GpuContext& gpu, std::string label) : gpu_(gpu), label_(std::move(label)) {}
    virtual ~Source() = default;
    virtual void stop() = 0;
    // Message court vers l'appareil source (tally…) ; faux si la source ne sait pas répondre.
    virtual bool sendControl(const std::string& msg) { (void)msg; return false; }
    bool isConnected() const { return connected_; }

    const std::string& label() const { return label_; }
    std::string streamId;                 // identité annoncée par la caméra (SRT Access Control : r=, u=, n=, k=…)
    std::string status() const { std::lock_guard<std::mutex> lk(statusMu_); return status_; }   // dernier « ZU STAT … » reçu
    // Intercom : voix du cadreur reçue (paquets « ZUA », PCM 16 bits 16 kHz mono), à vider par la boucle principale.
    std::vector<std::vector<int16_t>> takeTalk() { std::lock_guard<std::mutex> lk(statusMu_); return std::exchange(talk_, {}); }
    // Enregistrement ISO : copie brute du flux reçu (sans réencodage), ajoutée au fichier en cas de reconnexion.
    void startIso(const std::wstring& path) {
        std::lock_guard<std::mutex> lk(isoMu_);
        if (iso_) return;
        iso_ = _wfopen(path.c_str(), L"ab");
        isoPath_ = path;
    }
    void stopIso() {
        std::lock_guard<std::mutex> lk(isoMu_);
        if (iso_) { std::fclose(iso_); iso_ = nullptr; }
    }
    bool isoOn() { std::lock_guard<std::mutex> lk(isoMu_); return iso_ != nullptr; }
    uint64_t isoBytes() const { return isoBytes_; }
    FramePtr latest() {
        std::lock_guard<std::mutex> lk(mu_);
        return latest_;
    }
    SourceStats snapshot();          // remet les compteurs de débit à zéro (appel ~1 fois/s)

    // Tampon de replay (maquette 11) : les 30 dernières secondes du flux compressé, en mémoire.
    struct ReplayAu {
        std::shared_ptr<const std::vector<uint8_t>> data;
        int64_t pts = 0;
        double t = 0;      // heure d'arrivée (secondes, horloge monotone : replayClock())
        bool key = false;
    };
    static double replayClock();
    static constexpr double kReplaySeconds = 30;
    // Images entre t0 et t1, en commençant à l'image clé (avec SPS) qui précède t0.
    std::vector<ReplayAu> replayCopy(double t0, double t1);
    double replayOldest();   // heure de la plus ancienne image gardée (0 : rien)
    size_t replayBytes();     // mémoire occupée par le tampon
    bool keepReplay = true;  // faux pour les proxys et le lecteur de replay

    // Audio AAC (ADTS) reçu depuis le dernier appel ; on n'en garde qu'environ 2 s.
    struct AudioPacket {
        std::vector<uint8_t> adts;
        int64_t pts90k = -1;
    };
    std::vector<AudioPacket> takeAudio() {
        std::lock_guard<std::mutex> lk(audioMu_);
        return std::exchange(audio_, {});
    }

protected:
    // Pousse des octets TS ; décode les unités vidéo complètes.
    void feedTs(const uint8_t* p, size_t n);
    // Décode une unité d'accès (initialise le décodeur sur le premier SPS rencontré).
    void decodeAu(const uint8_t* au, size_t n, int64_t pts90k);
    virtual std::string transportStats() { return {}; }
    // Publie une image produite autrement que par le décodeur TS (fichiers vidéo, images).
    void publish(FramePtr f) {
        ++frames_;
        std::lock_guard<std::mutex> lk(mu_);
        latest_ = std::move(f);
    }

    GpuContext& gpu_;
    std::string label_;
    mutable std::mutex statusMu_;
    std::mutex isoMu_;
    FILE* iso_ = nullptr;
    std::wstring isoPath_;
    std::atomic<uint64_t> isoBytes_{0};
    std::string status_;
    std::vector<std::vector<int16_t>> talk_;
    std::atomic<bool> running_{true};
    std::atomic<bool> connected_{false};

private:
    std::unique_ptr<TsDemuxer> demux_;
    std::unique_ptr<MfH264Decoder> decoder_;
    bool decoderFailed_ = false;
    SpsInfo sps_;
    std::mutex mu_;
    FramePtr latest_;
    std::mutex audioMu_;
    std::vector<AudioPacket> audio_;
    std::mutex replayMu_;
    std::deque<ReplayAu> replay_;
    std::atomic<uint64_t> frames_{0}, bytes_{0}, errors_{0};
    std::atomic<double> decodeMsAcc_{0};
    uint64_t lastFrames_ = 0, lastBytes_ = 0;
    double lastDecodeMsAcc_ = 0;
    int64_t lastSnapshotTick_ = 0;
    // Mesure du retard à l'arrivée (fil de la source pour l'écriture, snapshot() pour la lecture : sous mu_).
    void noteArrival(int64_t pts90k);
    int64_t lagBaseUs_ = INT64_MAX;   // plus petit (arrivée − PTS) vu
    int64_t lastPts90k_ = -1;
    double lagSumMs_ = 0, lagMaxMs_ = -1;
    uint64_t lagCount_ = 0;
};

// Fichier .ts lu en mémoire puis rejoué en boucle au rythme de ses PTS.
// Plusieurs FileSource peuvent partager le même fichier : test de capacité (N décodeurs simultanés).
class FileSource : public Source {
public:
    struct Au { std::vector<uint8_t> data; int64_t pts; };
    static std::shared_ptr<const std::vector<Au>> load(const std::string& path);

    FileSource(GpuContext& gpu, std::string label, std::shared_ptr<const std::vector<Au>> aus);
    ~FileSource() override { stop(); }
    void stop() override;

private:
    void run();
    std::shared_ptr<const std::vector<Au>> aus_;
    std::thread thread_;
};

// Connexion SRT acceptée par la régie (une caméra = un appelant, identifié par son streamid).
class SrtSource : public Source {
public:
    SrtSource(GpuContext& gpu, std::string label, int socket);
    ~SrtSource() override { stop(); }
    void stop() override;

protected:
    std::string transportStats() override;

public:
    bool sendControl(const std::string& msg) override;

private:

private:
    void run();
    int sock_;
    std::thread thread_;
};

// Écoute SRT : un port, plusieurs caméras.
class SrtListener {
public:
    using OnSource = std::function<void(std::unique_ptr<Source>)>;
    bool start(GpuContext& gpu, int port, int latencyMs, OnSource onSource);
    void stop();
    ~SrtListener() { stop(); }

private:
    void run();
    GpuContext* gpu_ = nullptr;
    int listener_ = -1;
    int port_ = 0;
    OnSource onSource_;
    std::atomic<bool> running_{false};
    std::thread thread_;
};

}  // namespace zu
