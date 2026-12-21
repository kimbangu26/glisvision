// Écrans distants (maquettes 14 MONITOR et 15 TÉLÉCOMMANDE) : un petit serveur HTTP sur le réseau local.
// Un téléphone, une tablette ou un autre PC ouvre http://<ip de la régie>:7480 dans un navigateur,
// entre le code de son rôle (Observateur : Monitor, Assistant / Réalisateur : Télécommande) et voit
// PROGRAM, PREVIEW, les caméras, le son… La boucle principale publie l'état et les images ;
// les commandes reçues sont mises en file et exécutées par la boucle principale, après vérification des permissions.
#pragma once
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <atomic>
#include <condition_variable>
#include <deque>

namespace zu {

class RemoteServer {
public:
    struct Command {
        int role = -1;
        std::string action, arg, ip;
    };
    struct Client {
        std::string ip;
        int role = -1;
        std::chrono::steady_clock::time_point seen;
    };

    ~RemoteServer() { stop(); }
    bool start(int port);
    void stop();
    int port() const { return port_; }
    bool running() const { return running_; }

    // Code d'accès par rôle (indice = rôle de kRoleNames) ; vide : rôle sans accès distant.
    void setCode(int role, const std::string& code);
    std::string code(int role);

    void setState(std::string json);                              // JSON renvoyé par /etat (sans « role »)
    void setFrame(const std::string& feed, const uint8_t* bgra, int w, int h, int pitch);
    std::vector<std::string> wantedFeeds();                       // images demandées ces 3 dernières secondes
    std::vector<Command> takeCommands();
    std::vector<Client> clients();                                 // vus ces 10 dernières secondes

    // Intercom (bus isolé) : PCM 16 bits, 16 kHz, mono.
    struct TalkChunk {
        uint32_t seq = 0;
        std::string src, name;
        std::vector<int16_t> pcm;
        std::chrono::steady_clock::time_point at;
    };
    void pushTalk(const std::string& src, const std::string& name, const int16_t* pcm, size_t n, bool fromBrowser = false);
    std::vector<TalkChunk> takeIncoming();                         // voix des navigateurs, pour le casque de la régie
    std::vector<TalkChunk> takeForCameras();                       // toutes les voix du bus, à relayer aux cadreurs (Zu Camera)
    std::vector<std::string> talkers();                            // qui parle en ce moment
    int listeners();                                               // navigateurs qui écoutent l'intercom
    void setTalkAllowed(int role, bool on);                        // matrice des permissions « Intercom : parler »
    bool httpsReady() const;                                       // certificat prêt : https://… disponible

private:
    struct Feed {
        std::vector<uint8_t> bgr;    // 24 bits, lignes serrées
        int w = 0, h = 0;
        uint64_t seq = 0, jpegSeq = 0;
        std::vector<uint8_t> jpeg;
        std::chrono::steady_clock::time_point wanted;
    };
    void loop();
    void serve(uintptr_t sock, std::string ip);
    bool handle(void* conn, const std::string& ip, const std::string& req, const std::string& body);
    int roleOf(const std::string& code);

    int port_ = 0;
    std::atomic<bool> running_{false};
    uintptr_t listen_ = ~uintptr_t(0);
    std::thread thread_;
    std::atomic<int> active_{0};
    std::mutex mu_;
    std::string codes_[4];
    std::string state_ = "{}";
    std::map<std::string, Feed> feeds_;
    std::vector<Command> cmds_;
    std::map<std::string, Client> clients_;   // clé : ip + rôle
    bool talk_[4] = {false, false, false, false};
    uint32_t talkSeq_ = 0;
    std::deque<TalkChunk> talk_bus_;
    std::vector<TalkChunk> incoming_;
    std::vector<TalkChunk> forCams_;
    std::map<std::string, std::chrono::steady_clock::time_point> talkers_, listenSeen_;
    std::condition_variable talkCv_;
};

}  // namespace zu
