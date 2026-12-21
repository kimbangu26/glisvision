// Utilitaires H.264 Annex B (portable, sans dépendance de plateforme).
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace zu {

struct SpsInfo {
    int width = 0;          // après recadrage (frame_cropping)
    int height = 0;
    int profileIdc = 0;
    int levelIdc = 0;
};

// Parcourt les NAL d'une unité Annex B. f(type, ptr, len) reçoit le NAL sans code de démarrage.
template <class F>
void forEachNal(const uint8_t* p, size_t n, F&& f) {
    size_t i = 0, start = SIZE_MAX;
    auto emit = [&](size_t end) {
        if (start != SIZE_MAX && end > start) {
            size_t e = end;
            while (e > start && p[e - 1] == 0) --e;   // zéros de fin (code de démarrage sur 4 octets)
            if (e > start) f(p[start] & 0x1F, p + start, e - start);
        }
    };
    while (i + 3 <= n) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            emit(i);
            i += 3;
            start = i;
            continue;
        }
        ++i;
    }
    emit(n);
}

bool containsNal(const uint8_t* p, size_t n, int type);
inline bool isKeyFrame(const uint8_t* p, size_t n) { return containsNal(p, n, 5); }

// Analyse un NAL SPS (type 7, en-tête NAL inclus). Gère l'élimination des octets d'émulation.
bool parseSps(const uint8_t* nal, size_t len, SpsInfo& out);

// Cherche et analyse le premier SPS d'une unité Annex B.
bool findSps(const uint8_t* au, size_t n, SpsInfo& out);

}  // namespace zu
