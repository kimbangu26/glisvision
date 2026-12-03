#include "h264.h"

namespace zu {
namespace {

class BitReader {
public:
    BitReader(const std::vector<uint8_t>& d) : d_(d) {}
    uint32_t bit() {
        if (pos_ >= d_.size() * 8) { overrun_ = true; return 0; }
        uint32_t b = (d_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1;
        ++pos_;
        return b;
    }
    uint32_t bits(int n) { uint32_t v = 0; while (n--) v = (v << 1) | bit(); return v; }
    uint32_t ue() {
        int zeros = 0;
        while (bit() == 0) { if (++zeros > 31 || overrun_) { overrun_ = true; return 0; } }
        return ((1u << zeros) - 1) + bits(zeros);
    }
    int32_t se() { uint32_t k = ue(); return (k & 1) ? int32_t((k + 1) / 2) : -int32_t(k / 2); }
    bool overrun() const { return overrun_; }
private:
    const std::vector<uint8_t>& d_;
    size_t pos_ = 0;
    bool overrun_ = false;
};

void skipScalingList(BitReader& br, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size; ++j) {
        if (next != 0) next = (last + br.se() + 256) % 256;
        last = next == 0 ? last : next;
    }
}

}  // namespace

bool containsNal(const uint8_t* p, size_t n, int type) {
    bool found = false;
    forEachNal(p, n, [&](int t, const uint8_t*, size_t) { if (t == type) found = true; });
    return found;
}

bool parseSps(const uint8_t* nal, size_t len, SpsInfo& out) {
    if (len < 4 || (nal[0] & 0x1F) != 7) return false;
    // RBSP : retirer les 0x03 d'émulation (00 00 03 -> 00 00)
    std::vector<uint8_t> rbsp;
    rbsp.reserve(len);
    int zeros = 0;
    for (size_t i = 1; i < len; ++i) {
        if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
        rbsp.push_back(nal[i]);
        zeros = nal[i] == 0 ? zeros + 1 : 0;
    }
    BitReader br(rbsp);
    out.profileIdc = int(br.bits(8));
    br.bits(8);                       // constraint flags
    out.levelIdc = int(br.bits(8));
    br.ue();                          // seq_parameter_set_id
    uint32_t chromaFormat = 1;
    const int p = out.profileIdc;
    if (p == 100 || p == 110 || p == 122 || p == 244 || p == 44 || p == 83 || p == 86 || p == 118 ||
        p == 128 || p == 138 || p == 139 || p == 134 || p == 135) {
        chromaFormat = br.ue();
        if (chromaFormat == 3) br.bit();  // separate_colour_plane_flag
        br.ue(); br.ue();                 // bit_depth luma / chroma
        br.bit();                         // qpprime_y_zero_transform_bypass_flag
        if (br.bit()) {                   // seq_scaling_matrix_present_flag
            int count = chromaFormat != 3 ? 8 : 12;
            for (int i = 0; i < count; ++i)
                if (br.bit()) skipScalingList(br, i < 6 ? 16 : 64);
        }
    }
    br.ue();                              // log2_max_frame_num_minus4
    uint32_t pocType = br.ue();
    if (pocType == 0) {
        br.ue();
    } else if (pocType == 1) {
        br.bit(); br.se(); br.se();
        uint32_t cycle = br.ue();
        for (uint32_t i = 0; i < cycle && !br.overrun(); ++i) br.se();
    }
    br.ue();                              // max_num_ref_frames
    br.bit();                             // gaps_in_frame_num_value_allowed_flag
    uint32_t wMbs = br.ue() + 1;
    uint32_t hMapUnits = br.ue() + 1;
    uint32_t frameMbsOnly = br.bit();
    if (!frameMbsOnly) br.bit();          // mb_adaptive_frame_field_flag
    br.bit();                             // direct_8x8_inference_flag
    uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (br.bit()) { cl = br.ue(); cr = br.ue(); ct = br.ue(); cb = br.ue(); }
    if (br.overrun()) return false;

    uint32_t cropUnitX = 1, cropUnitY = 2 - frameMbsOnly;
    if (chromaFormat == 1) { cropUnitX = 2; cropUnitY *= 2; }
    else if (chromaFormat == 2) { cropUnitX = 2; }
    out.width = int(wMbs * 16 - cropUnitX * (cl + cr));
    out.height = int((2 - frameMbsOnly) * hMapUnits * 16 - cropUnitY * (ct + cb));
    return out.width > 0 && out.height > 0;
}

bool findSps(const uint8_t* au, size_t n, SpsInfo& out) {
    bool ok = false;
    forEachNal(au, n, [&](int t, const uint8_t* p, size_t l) {
        if (!ok && t == 7) ok = parseSps(p, l, out);
    });
    return ok;
}

}  // namespace zu
