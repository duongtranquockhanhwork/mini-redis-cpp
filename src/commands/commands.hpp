#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <unordered_set>

#include "core/engine.hpp"
#include "util/strings.hpp"

namespace mr {

// One table per topic; Engine merges them into its lookup dict.
struct CommandGroup {
    std::string_view name;
    std::span<const CommandSpec> commands;
};
std::vector<CommandGroup> commandGroups();

std::span<const CommandSpec> keyCommands();
std::span<const CommandSpec> stringCommands();
std::span<const CommandSpec> listCommands();
std::span<const CommandSpec> hashCommands();
std::span<const CommandSpec> setCommands();
std::span<const CommandSpec> zsetCommands();
std::span<const CommandSpec> pubsubCommands();
std::span<const CommandSpec> transactionCommands();
std::span<const CommandSpec> connectionCommands();
std::span<const CommandSpec> replicationCommands();
std::span<const CommandSpec> serverCommands();

constexpr unsigned kStore = kWrite | kGrows;

// Reported where client libraries look for the Redis version, because some of
// them switch features on and off by it.
inline constexpr std::string_view kCompatibleVersion = "7.0.0";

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
// EX, PX, EXAT and PXAT as used by SET and GETEX: must be positive.
bool isTtlOption(std::string_view lowerCaseOption);
bool parseTtlOption(Command& c, std::string_view lowerCaseOption, std::string_view value,
                    std::optional<std::int64_t>& deadline);
// Gives an existing key a deadline. One that has already passed deletes it.
void applyDeadline(Command& c, std::string_view key, Keyspace::Entry& entry, std::int64_t deadline);

// The timeout of a blocking command: seconds with a fraction, 0 for forever.
bool parseTimeout(Command& c, std::string_view text, std::int64_t& millis);

// "numkeys key [key ...]" starting at args[at].
bool parseKeyCount(Command& c, std::size_t at, Args& keys);

// Options shared by SCAN, HSCAN, SSCAN and ZSCAN.
struct ScanRequest {
    std::uint64_t cursor = 0;
    std::string_view pattern = "*";
    std::string type;
    std::int64_t count = 10;

    bool parse(Command& c, std::size_t cursorAt, bool allowType);

    // Calls step(cursor) -> next cursor until about `count` elements were
    // visited. Bounded, so that a sparse table cannot make one call run long.
    template <class Step>
    void run(const std::size_t& visited, Step step) {
        std::int64_t buckets = count > INT64_MAX / 10 ? INT64_MAX : count * 10;
        do {
            cursor = step(cursor);
        } while (cursor != 0 && visited < static_cast<std::size_t>(count) && --buckets > 0);
    }

    void reply(Command& c, std::span<const std::string_view> found) const {
        c.reply.array(2);
        c.reply.bulk(std::to_string(cursor));
        c.reply.array(found.size());
        for (const auto item : found) c.reply.bulk(item);
    }
};

// The commands that pick random elements take a count: that many different ones
// if it is positive, and with repeats allowed if it is negative.
bool parseRandomCount(Command& c, std::string_view text, std::int64_t& count);

inline std::string_view nameOf(std::string_view member) { return member; }
template <class V>
std::string_view nameOf(const std::pair<std::string_view, V>& element) {
    return element.first;
}

// For a Hash, Set or ZSet that is not empty. The elements are views, valid until
// the collection changes.
template <class Collection>
auto pickRandom(Random& rng, Collection& from, std::int64_t count) {
    std::vector<decltype(from.random(rng))> picked;
    if (count < 0) {
        for (; count < 0; ++count) picked.push_back(from.random(rng));
        return picked;
    }
    const auto wanted = std::min(static_cast<std::size_t>(count), from.size());
    if (wanted < from.size() / 3) {
        // Few out of many: draw until there are enough different ones.
        std::unordered_set<std::string_view> seen;
        while (picked.size() < wanted) {
            const auto element = from.random(rng);
            if (seen.insert(nameOf(element)).second) picked.push_back(element);
        }
        return picked;
    }
    // Otherwise the first steps of shuffling everything.
    from.forEach([&](auto... parts) { picked.push_back({parts...}); });
    for (std::size_t i = 0; i < wanted; ++i) std::swap(picked[i], picked[i + rng.below(picked.size() - i)]);
    picked.resize(wanted);
    return picked;
}

void copyValue(const Object& from, Object& to);

// The COMMAND command: names, arity, and the documentation that redis-cli shows
// while typing.
void commandCommand(Command& c);

}  // namespace mr
