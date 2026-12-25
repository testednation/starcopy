#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>

namespace sc {

// Compact, zero-dependency streaming xxHash64 implementation (public domain algorithm)
class XxHash64 {
public:
    explicit XxHash64(uint64_t seed = 0) { reset(seed); }

    void reset(uint64_t seed = 0) {
        total_len_ = 0;
        buf_len_ = 0;
        v1_ = seed + P1 + P2;
        v2_ = seed + P2;
        v3_ = seed;
        v4_ = seed - P1;
    }

    void update(const void* input, size_t len) {
        if (!len) return;
        const uint8_t* p = static_cast<const uint8_t*>(input);
        const uint8_t* end = p + len;
        total_len_ += len;

        if (buf_len_ + len < 32) {
            std::memcpy(buf_ + buf_len_, p, len);
            buf_len_ += len;
            return;
        }

        if (buf_len_ > 0) {
            size_t fill = 32 - buf_len_;
            std::memcpy(buf_ + buf_len_, p, fill);
            v1_ = round(v1_, read64(buf_ + 0));
            v2_ = round(v2_, read64(buf_ + 8));
            v3_ = round(v3_, read64(buf_ + 16));
            v4_ = round(v4_, read64(buf_ + 24));
            p += fill;
            buf_len_ = 0;
        }

        while (p + 32 <= end) {
            v1_ = round(v1_, read64(p + 0));
            v2_ = round(v2_, read64(p + 8));
            v3_ = round(v3_, read64(p + 16));
            v4_ = round(v4_, read64(p + 24));
            p += 32;
        }

        if (p < end) {
            buf_len_ = static_cast<size_t>(end - p);
            std::memcpy(buf_, p, buf_len_);
        }
    }

    uint64_t digest() const {
        uint64_t h64;
        if (total_len_ >= 32) {
            h64 = rotl(v1_, 1) + rotl(v2_, 7) + rotl(v3_, 12) + rotl(v4_, 18);
            h64 = merge_round(h64, v1_);
            h64 = merge_round(h64, v2_);
            h64 = merge_round(h64, v3_);
            h64 = merge_round(h64, v4_);
        } else {
            h64 = v3_ + P5;
        }
        h64 += total_len_;

        const uint8_t* p = buf_;
        const uint8_t* end = buf_ + buf_len_;
        while (p + 8 <= end) {
            uint64_t k1 = round(0, read64(p));
            h64 ^= k1;
            h64 = rotl(h64, 27) * P1 + P4;
            p += 8;
        }
        if (p + 4 <= end) {
            h64 ^= static_cast<uint64_t>(read32(p)) * P1;
            h64 = rotl(h64, 23) * P2 + P3;
            p += 4;
        }
        while (p < end) {
            h64 ^= static_cast<uint64_t>(*p++) * P5;
            h64 = rotl(h64, 11) * P1;
        }

        h64 ^= h64 >> 33;
        h64 *= P2;
        h64 ^= h64 >> 29;
        h64 *= P3;
        h64 ^= h64 >> 32;
        return h64;
    }

private:
    static constexpr uint64_t P1 = 11400714785074694791ULL;
    static constexpr uint64_t P2 = 14029467366897019727ULL;
    static constexpr uint64_t P3 = 1609587929392839161ULL;
    static constexpr uint64_t P4 = 9650029242287828579ULL;
    static constexpr uint64_t P5 = 2870177450012600261ULL;

    static inline uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
    static inline uint64_t read64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
    static inline uint32_t read32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
    static inline uint64_t round(uint64_t acc, uint64_t input) {
        acc += input * P2;
        acc = rotl(acc, 31);
        acc *= P1;
        return acc;
    }
    static inline uint64_t merge_round(uint64_t acc, uint64_t val) {
        val = round(0, val);
        acc ^= val;
        acc = acc * P1 + P4;
        return acc;
    }

    uint64_t v1_{0}, v2_{0}, v3_{0}, v4_{0};
    uint64_t total_len_{0};
    uint8_t buf_[32]{};
    size_t buf_len_{0};
};

} // namespace sc
