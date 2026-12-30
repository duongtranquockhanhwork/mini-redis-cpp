#include "core/keyspace.hpp"

namespace mr {

bool Keyspace::isExpired(const Entry& entry) const {
    if (mode_ == ExpiryMode::Ignore || entry.value.expirySlot == Object::kNoExpiry) return false;
    return *expiry_.deadline(entry) <= now_;
}

Keyspace::Entry* Keyspace::peek(std::string_view key) {
    Entry* entry = dict_.find(key);
    if (entry == nullptr || !isExpired(*entry)) return entry;
    if (mode_ == ExpiryMode::Remove) removeOwn(*entry, Removal::Expired);
    return nullptr;
}

Keyspace::Entry* Keyspace::find(std::string_view key) {
    Entry* entry = peek(key);
    if (entry) touch(*entry);
    return entry;
}

std::pair<Keyspace::Entry*, bool> Keyspace::findOrInsert(std::string_view key) {
    if (Entry* entry = find(key)) return {entry, false};
    Entry* entry = dict_.findOrInsert(key).first;
    touch(*entry);
    return {entry, true};
}

bool Keyspace::erase(std::string_view key) {
    Entry* entry = find(key);
    if (entry == nullptr) return false;
    expiry_.remove(*entry);
    return dict_.erase(entry->key);
}

void Keyspace::clear() {
    expiry_.clear();
    dict_.clear();
}

void Keyspace::removeOwn(Entry& entry, Removal reason) {
    const std::string key = entry.key;
    expiry_.remove(entry);
    dict_.erase(key);
    if (onRemoved) onRemoved(key, reason);
}

std::size_t Keyspace::expireDue(std::size_t limit) {
    std::size_t removed = 0;
    while (removed < limit) {
        const auto deadline = nextDeadline();
        if (!deadline || *deadline > now_) break;
        removeOwn(*expiry_.top().entry, Removal::Expired);
        ++removed;
    }
    return removed;
}

// Exact LRU needs a linked list through all keys: 16 bytes per key and pointer
// writes on every read. Looking at a few random keys and evicting the one idle
// the longest costs 4 bytes per key and, in practice, rarely hits a hot key.
bool Keyspace::evictOne(EvictionPolicy policy, std::size_t samples) {
    Entry* victim = nullptr;
    switch (policy) {
        case EvictionPolicy::NoEviction: return false;
        case EvictionPolicy::AllKeysRandom: victim = dict_.randomEntry(rng_); break;
        case EvictionPolicy::VolatileTtl:
            if (!expiry_.empty()) victim = expiry_.top().entry;
            break;
        case EvictionPolicy::AllKeysLru:
        case EvictionPolicy::VolatileLru: {
            const bool all = policy == EvictionPolicy::AllKeysLru;
            if (!all && expiry_.empty()) return false;
            std::uint32_t longestIdle = 0;
            for (std::size_t i = 0; i < samples; ++i) {
                Entry* candidate = all ? dict_.randomEntry(rng_) : expiry_[rng_.below(expiry_.size())].entry;
                if (candidate == nullptr) return false;
                // Unsigned subtraction stays correct when the clock wraps.
                const std::uint32_t idle = static_cast<std::uint32_t>(now_) - candidate->value.lastUsed;
                if (victim == nullptr || idle > longestIdle) {
                    victim = candidate;
                    longestIdle = idle;
                }
            }
            break;
        }
    }
    if (victim == nullptr) return false;
    removeOwn(*victim, Removal::Evicted);
    return true;
}

Keyspace::Entry* Keyspace::randomLiveEntry() {
    for (int attempts = 0;; ++attempts) {
        Entry* entry = dict_.randomEntry(rng_);
        if (entry == nullptr || !isExpired(*entry)) return entry;
        // A replica may hold nothing but expired keys that it must not delete.
        if (mode_ != ExpiryMode::Remove && attempts == 100) return nullptr;
        if (mode_ == ExpiryMode::Remove) removeOwn(*entry, Removal::Expired);
    }
}

}  // namespace mr
