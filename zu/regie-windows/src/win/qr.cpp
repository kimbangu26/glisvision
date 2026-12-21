#include "qr.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace zu {
namespace {

constexpr int kSize = 33;          // version 4
constexpr int kDataCodewords = 64; // correction M : 2 blocs de 32 octets de données
constexpr int kBlocks = 2;
constexpr int kEccPerBlock = 18;

uint8_t gfMul(uint8_t x, uint8_t y) {   // GF(256), polynôme 0x11D
    int z = 0;
    for (int i = 7; i >= 0; --i) {
        z = (z << 1) ^ ((z >> 7) * 0x11D);
        z ^= ((y >> i) & 1) * x;
    }
    return uint8_t(z);
}

std::vector<uint8_t> rsDivisor(int degree) {
    std::vector<uint8_t> r(size_t(degree), 0);
    r.back() = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (size_t j = 0; j < r.size(); ++j) {
            r[j] = gfMul(r[j], root);
            if (j + 1 < r.size()) r[j] ^= r[j + 1];
        }
        root = gfMul(root, 0x02);
    }
    return r;
}

std::vector<uint8_t> rsRemainder(const std::vector<uint8_t>& data, const std::vector<uint8_t>& div) {
    std::vector<uint8_t> r(div.size(), 0);
    for (uint8_t b : data) {
        const uint8_t f = uint8_t(b ^ r[0]);
        r.erase(r.begin());
        r.push_back(0);
        for (size_t i = 0; i < r.size(); ++i) r[i] ^= gfMul(div[i], f);
    }
    return r;
}

struct Grid {
    std::vector<bool> m = std::vector<bool>(kSize * kSize, false), fn = std::vector<bool>(kSize * kSize, false);
    void setFn(int x, int y, bool dark) { m[size_t(y * kSize + x)] = dark; fn[size_t(y * kSize + x)] = true; }
};

void drawFormat(Grid& g, int mask) {
    const int data = (0 << 3) | mask;   // correction M = 00
    int rem = data;
    for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    const int bits = ((data << 10) | rem) ^ 0x5412;
    auto bit = [&](int i) { return ((bits >> i) & 1) != 0; };
    for (int i = 0; i <= 5; ++i) g.setFn(8, i, bit(i));
    g.setFn(8, 7, bit(6));
    g.setFn(8, 8, bit(7));
    g.setFn(7, 8, bit(8));
    for (int i = 9; i < 15; ++i) g.setFn(14 - i, 8, bit(i));
    for (int i = 0; i < 8; ++i) g.setFn(kSize - 1 - i, 8, bit(i));
    for (int i = 8; i < 15; ++i) g.setFn(8, kSize - 15 + i, bit(i));
    g.setFn(8, kSize - 8, true);   // module sombre fixe
}

}  // namespace

QrCode qrEncode(const std::string& text) {
    QrCode out;
    if (text.size() > 62) return out;

    // --- bits : mode octet (0100), longueur sur 8 bits, données, terminaison, bourrage
    std::vector<int> bits;
    auto put = [&](int v, int n) { for (int i = n - 1; i >= 0; --i) bits.push_back((v >> i) & 1); };
    put(4, 4);
    put(int(text.size()), 8);
    for (unsigned char c : text) put(c, 8);
    const int cap = kDataCodewords * 8;
    put(0, std::min(4, cap - int(bits.size())));
    while (bits.size() % 8) bits.push_back(0);
    std::vector<uint8_t> data;
    for (size_t i = 0; i < bits.size(); i += 8) {
        int b = 0;
        for (int k = 0; k < 8; ++k) b = (b << 1) | bits[i + size_t(k)];
        data.push_back(uint8_t(b));
    }
    for (uint8_t pad = 0xEC; data.size() < size_t(kDataCodewords); pad ^= 0xEC ^ 0x11) data.push_back(pad);

    // --- correction d'erreurs par bloc, puis entrelacement
    const auto div = rsDivisor(kEccPerBlock);
    const int per = kDataCodewords / kBlocks;
    std::vector<std::vector<uint8_t>> blocks, eccs;
    for (int b = 0; b < kBlocks; ++b) {
        blocks.emplace_back(data.begin() + b * per, data.begin() + (b + 1) * per);
        eccs.push_back(rsRemainder(blocks.back(), div));
    }
    std::vector<uint8_t> all;
    for (int i = 0; i < per; ++i)
        for (int b = 0; b < kBlocks; ++b) all.push_back(blocks[size_t(b)][size_t(i)]);
    for (int i = 0; i < kEccPerBlock; ++i)
        for (int b = 0; b < kBlocks; ++b) all.push_back(eccs[size_t(b)][size_t(i)]);

    // --- motifs fixes
    Grid g;
    for (int i = 0; i < kSize; ++i) { g.setFn(6, i, i % 2 == 0); g.setFn(i, 6, i % 2 == 0); }
    const int finders[3][2] = {{3, 3}, {kSize - 4, 3}, {3, kSize - 4}};
    for (auto& f : finders)
        for (int dy = -4; dy <= 4; ++dy)
            for (int dx = -4; dx <= 4; ++dx) {
                const int x = f[0] + dx, y = f[1] + dy;
                if (x < 0 || y < 0 || x >= kSize || y >= kSize) continue;
                const int d = std::max(std::abs(dx), std::abs(dy));
                g.setFn(x, y, d != 2 && d != 4);
            }
    for (int dy = -2; dy <= 2; ++dy)   // motif d'alignement (26, 26)
        for (int dx = -2; dx <= 2; ++dx) g.setFn(26 + dx, 26 + dy, std::max(std::abs(dx), std::abs(dy)) != 1);
    drawFormat(g, 0);   // réserve les zones de format

    // --- placement en zigzag
    size_t i = 0;
    for (int right = kSize - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < kSize; ++vert)
            for (int j = 0; j < 2; ++j) {
                const int x = right - j;
                const bool upward = ((right + 1) & 2) == 0;
                const int y = upward ? kSize - 1 - vert : vert;
                const size_t k = size_t(y * kSize + x);
                if (!g.fn[k] && i < all.size() * 8) {
                    g.m[k] = ((all[i >> 3] >> (7 - (i & 7))) & 1) != 0;
                    ++i;
                }
            }
    }
    // --- masque 0 : (x + y) pair
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x) {
            const size_t k = size_t(y * kSize + x);
            if (!g.fn[k] && (x + y) % 2 == 0) g.m[k] = !g.m[k];
        }
    drawFormat(g, 0);

    out.size = kSize;
    out.modules = g.m;
    return out;
}

}  // namespace zu
