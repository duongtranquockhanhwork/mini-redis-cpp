#include "util/siphash.hpp"

#include <bit>
#include <cstring>
#include <random>

namespace mr {
namespace {

struct Seed {
    std::uint64_t k0;
    std::uint64_t k1;
    Seed() {
        std::random_device rd;
        k0 = (std::uint64_t{rd()} << 32) | rd();
        k1 = (std::uint64_t{rd()} << 32) | rd();
    }
};

struct State {
    std::uint64_t v0, v1, v2, v3;
    void round() {
        v0 += v1;
        v1 = std::rotl(v1, 13);
        v1 ^= v0;
        v0 = std::rotl(v0, 32);
        v2 += v3;
        v3 = std::rotl(v3, 16);
        v3 ^= v2;
        v0 += v3;
        v3 = std::rotl(v3, 21);
        v3 ^= v0;
        v2 += v1;
        v1 = std::rotl(v1, 17);
        v1 ^= v2;
        v2 = std::rotl(v2, 32);
    }
};

}  // namespace

std::uint64_t siphash13(std::string_view bytes, std::uint64_t k0, std::uint64_t k1) {
    static_assert(std::endian::native == std::endian::little);
    State s{k0 ^ 0x736f6d6570736575ULL, k1 ^ 0x646f72616e646f6dULL, k0 ^ 0x6c7967656e657261ULL,
            k1 ^ 0x7465646279746573ULL};

    const char* p = bytes.data();
    std::size_t left = bytes.size();
    for (; left >= 8; p += 8, left -= 8) {
        std::uint64_t m;
        std::memcpy(&m, p, 8);
        s.v3 ^= m;
        s.round();
        s.v0 ^= m;
    }
    std::uint64_t last = std::uint64_t{bytes.size()} << 56;
    for (std::size_t i = 0; i < left; ++i) {
        last |= std::uint64_t{static_cast<unsigned char>(p[i])} << (8 * i);
    }
    s.v3 ^= last;
    s.round();
    s.v0 ^= last;
    s.v2 ^= 0xff;
    s.round();
    s.round();
    s.round();
    return s.v0 ^ s.v1 ^ s.v2 ^ s.v3;
}

std::uint64_t hashBytes(std::string_view bytes) {
    static const Seed seed;
    return siphash13(bytes, seed.k0, seed.k1);
}

}  // namespace mr
