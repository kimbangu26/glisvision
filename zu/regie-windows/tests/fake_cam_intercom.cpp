// Outil d'essai (non installé) : se fait passer pour un téléphone Zu Camera sur la liaison SRT principale
// et vérifie l'intercom des cadreurs.
//   zu_fake_cam_intercom [hôte] [port] [secondes] [code d'appairage]
// Envoie un la (440 Hz) en paquets « ZUA » pendant 3 s, puis affiche les paquets « ZUA » reçus de la régie (par nom).
#include <srt.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "127.0.0.1";
    const int port = argc > 2 ? std::atoi(argv[2]) : 7401;
    const int secs = argc > 3 ? std::atoi(argv[3]) : 8;
    srt_startup();
    SRTSOCKET s = srt_create_socket();
    const int live = SRTT_LIVE, lat = 120;
    srt_setsockflag(s, SRTO_TRANSTYPE, &live, sizeof live);
    srt_setsockflag(s, SRTO_LATENCY, &lat, sizeof lat);
    const std::string code = argc > 4 ? argv[4] : "";   // code d'appairage affiché par la régie (sinon : demande à accepter)
    const std::string sid = "#!::r=zu/essai/main,m=publish,u=E55A1234,n=Mire" + (code.empty() ? std::string() : ",k=" + code);
    srt_setsockflag(s, SRTO_STREAMID, sid.c_str(), int(sid.size()));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(u_short(port));
    inet_pton(AF_INET, host, &a.sin_addr);
    if (srt_connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == SRT_ERROR) {
        std::printf("connexion impossible : %s\n", srt_getlasterror_str());
        return 1;
    }
    std::printf("relié à %s:%d\n", host, port);
    std::atomic<bool> run{true};
    std::mutex mu;
    std::map<std::string, std::pair<int, int>> got;   // nom -> (paquets, crête)
    std::map<std::string, int> ctl;
    std::thread rx([&] {
        const int to = 500;
        srt_setsockflag(s, SRTO_RCVTIMEO, &to, sizeof to);
        char b[1500];
        while (run) {
            const int n = srt_recvmsg(s, b, sizeof b);
            if (n <= 0) continue;
            std::lock_guard<std::mutex> lk(mu);
            if (n > 5 && std::memcmp(b, "ZUA", 3) == 0) {
                const int nl = uint8_t(b[4]);
                const std::string nm(b + 5, size_t(nl));
                int pk = 0;
                for (int i = 5 + nl; i + 1 < n; i += 2) { int16_t v; std::memcpy(&v, b + i, 2); pk = std::max(pk, std::abs(int(v))); }
                auto& g = got[nm];
                ++g.first;
                g.second = std::max(g.second, pk);
            } else ctl[std::string(b, size_t(std::min(n, 14)))]++;
        }
    });
    std::this_thread::sleep_for(std::chrono::seconds(1));
    // 3 s de la à 440 Hz, 600 échantillons (37,5 ms) par paquet, au rythme réel
    std::vector<int16_t> pcm(600);
    int64_t t = 0;
    auto next = std::chrono::steady_clock::now();
    for (int p = 0; p < 80; ++p) {
        for (auto& v : pcm) { v = int16_t(8000 * std::sin(2 * 3.14159265 * 440 * double(t) / 16000)); ++t; }
        std::string m("ZUA", 3);
        m += char(0);
        m += char(0);
        m.append(reinterpret_cast<const char*>(pcm.data()), pcm.size() * 2);
        srt_sendmsg2(s, m.data(), int(m.size()), nullptr);
        next += std::chrono::microseconds(37500);
        std::this_thread::sleep_until(next);
    }
    std::printf("envoyé : 80 paquets de voix (3 s)\n");
    std::this_thread::sleep_for(std::chrono::seconds(std::max(1, secs - 4)));
    run = false;
    rx.join();
    std::lock_guard<std::mutex> lk(mu);
    for (auto& [k, v] : ctl) std::printf("contrôle reçu : « %s… » x%d\n", k.c_str(), v);
    for (auto& [k, v] : got) std::printf("voix reçue de « %s » : %d paquets, crête %d\n", k.c_str(), v.first, v.second);
    if (got.empty()) std::printf("aucune voix reçue\n");
    srt_close(s);
    srt_cleanup();
    return 0;
}
