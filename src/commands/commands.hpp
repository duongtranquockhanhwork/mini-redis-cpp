#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

#include "core/engine.hpp"
#include "util/strings.hpp"

namespace mr {

// One table per data type; Engine merges them into its lookup dict.
std::span<const CommandSpec> keyCommands();
std::span<const CommandSpec> stringCommands();
std::span<const CommandSpec> listCommands();
std::span<const CommandSpec> hashCommands();
std::span<const CommandSpec> setCommands();
std::span<const CommandSpec> zsetCommands();
std::span<const CommandSpec> pubsubCommands();
std::span<const CommandSpec> serverCommands();

// Redis index ranges are inclusive and may count from the end (-1 is last).
// Converts one to the half-open range [first, last) clamped to size.
struct IndexRange {
    std::size_t first = 0;
    std::size_t last = 0;
    std::size_t count() const { return last - first; }
};

inline IndexRange resolveRange(std::int64_t start, std::int64_t stop, std::size_t size) {
    const auto n = static_cast<std::int64_t>(size);
    if (start < 0) start = std::max<std::int64_t>(start + n, 0);
    if (stop < 0) stop += n;
    stop = std::min(stop, n - 1);
    if (start > stop || start >= n) return {};
    return {static_cast<std::size_t>(start), static_cast<std::size_t>(stop) + 1};
}

// Turns a TTL argument into an absolute deadline in milliseconds, or replies
// with an error if it overflows. `relative` adds the current time.
bool toDeadline(Command& c, std::int64_t value, bool seconds, bool relative, std::int64_t& deadline);

}  // namespace mr
