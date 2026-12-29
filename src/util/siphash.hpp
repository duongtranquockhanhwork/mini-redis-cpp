#pragma once

#include <cstdint>
#include <string_view>

namespace mr {

// SipHash-1-3 keyed with a per-process random seed. Keys come from the
// network, so an unkeyed hash would let a client build collisions on purpose
// and turn O(1) lookups into linear scans.
std::uint64_t hashBytes(std::string_view bytes);

// Exposed for tests with a fixed key.
std::uint64_t siphash13(std::string_view bytes, std::uint64_t k0, std::uint64_t k1);

}  // namespace mr
