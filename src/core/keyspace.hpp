#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

#include "core/expiry_heap.hpp"
#include "core/object.hpp"

namespace mr {

enum class EvictionPolicy { NoEviction, AllKeysLru, AllKeysRandom, VolatileLru, VolatileTtl };

// What happens to a key once its deadline has passed.
enum class ExpiryMode {
    Remove,  // it is deleted and reported through onRemoved
    Hide,    // on a replica: it looks deleted, but stays until the primary says so
    Ignore,  // while applying a log, which has a DEL for every key that expired
};

// The database: keys, values, deadlines and the choice of what to evict.
// It knows nothing about the network or the AOF; it reports keys it removes on
// its own initiative through onRemoved.
class Keyspace {
public:
    using Entry = Dict<Object>::Entry;

    // Called after a key expired or was evicted, i.e. disappeared without a
    // client command naming it.
    enum class Removal { Expired, Evicted };
    std::function<void(std::string_view key, Removal)> onRemoved;

    void setNow(std::int64_t unixMillis) { now_ = unixMillis; }
    std::int64_t now() const { return now_; }

    ExpiryMode expiryMode() const { return mode_; }
    void setExpiryMode(ExpiryMode mode) { mode_ = mode; }

    // Finds a live key and marks it as used. A key past its deadline is
    // reported as missing.
    Entry* find(std::string_view key);
    // The same without marking it: looking at a key is not using it.
    Entry* peek(std::string_view key);
    // The entry for key, created as an empty string if missing.
    std::pair<Entry*, bool> findOrInsert(std::string_view key);
    bool erase(std::string_view key);
    void clear();

    std::size_t size() const { return dict_.size(); }
    std::size_t expiringCount() const { return expiry_.size(); }

    void setDeadline(Entry& entry, std::int64_t deadline) { expiry_.set(entry, deadline); }
    bool clearDeadline(Entry& entry) { return expiry_.remove(entry); }
    std::optional<std::int64_t> deadline(const Entry& entry) const { return expiry_.deadline(entry); }
    // When expireDue has work to do next.
    std::optional<std::int64_t> nextDeadline() const {
        if (expiry_.empty() || mode_ != ExpiryMode::Remove) return std::nullopt;
        return expiry_.top().deadline;
    }

    // Removes up to `limit` keys whose deadline has passed.
    std::size_t expireDue(std::size_t limit);
    // Removes one key chosen by the policy; false if there is no candidate.
    bool evictOne(EvictionPolicy policy, std::size_t samples);

    void rehashStep(std::size_t buckets) { dict_.rehashStep(buckets); }
    bool rehashing() const { return dict_.rehashing(); }
    Entry* randomLiveEntry();
    Random& random() { return rng_; }

    template <class F>
    void forEachLive(F&& f) const {
        dict_.forEach([&](Entry& entry) {
            if (!isExpired(entry)) f(entry);
        });
    }
    template <class F>
    std::uint64_t scanLive(std::uint64_t cursor, F&& f) const {
        return dict_.scan(cursor, [&](Entry& entry) {
            if (!isExpired(entry)) f(entry);
        });
    }

private:
    bool isExpired(const Entry& entry) const;
    void removeOwn(Entry& entry, Removal reason);
    void touch(Entry& entry) const { entry.value.lastUsed = static_cast<std::uint32_t>(now_); }

    Dict<Object> dict_;
    ExpiryHeap expiry_;
    Random rng_;
    std::int64_t now_ = 0;
    ExpiryMode mode_ = ExpiryMode::Remove;
};

}  // namespace mr
