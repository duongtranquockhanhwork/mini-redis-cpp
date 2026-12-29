#pragma once

#include <cstdint>

namespace mr {

// xorshift64*: small, fast and good enough for sampling and skip-list levels.
class Random {
public:
    explicit Random(std::uint64_t seed = 0x9E3779B97F4A7C15ULL) : state_(seed ? seed : 1) {}

    std::uint64_t next() {
        state_ ^= state_ >> 12;
        state_ ^= state_ << 25;
        state_ ^= state_ >> 27;
        return state_ * 0x2545F4914F6CDD1DULL;
    }

    // Uniform enough for n far below 2^64 (modulo bias is negligible).
    std::uint64_t below(std::uint64_t n) { return next() % n; }

private:
    std::uint64_t state_;
};

}  // namespace mr
