#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "util/memory.hpp"
#include "util/random.hpp"
#include "util/siphash.hpp"

namespace mr {

// Hash table from strings to V with separate chaining and incremental resize.
//
// A normal hash table moves every entry when it grows, which would freeze a
// single-threaded server for as long as that takes. Here a resize only
// allocates the new bucket array; both arrays then stay live and every
// operation moves one more bucket until the old one is empty.
//
// Entries are individually allocated and never move, so pointers to them stay
// valid until they are erased. ZSet and ExpiryHeap rely on that.
template <class V>
class Dict {
public:
    struct Entry {
        Entry* next;
        const std::uint64_t hash;
        const std::string key;
        V value;
    };

    Dict() = default;
    Dict(const Dict&) = delete;
    Dict& operator=(const Dict&) = delete;
    ~Dict() { clear(); }

    std::size_t size() const { return tables_[0].used + tables_[1].used; }
    bool empty() const { return size() == 0; }
    bool rehashing() const { return tables_[1].buckets != nullptr; }
    std::size_t bucketCount() const { return tables_[0].count() + tables_[1].count(); }

    Entry* find(std::string_view key) {
        if (empty()) return nullptr;
        rehashStep();
        return findHashed(key, hashBytes(key));
    }

    // Returns the entry for key, creating it with a default value if missing.
    std::pair<Entry*, bool> findOrInsert(std::string_view key) {
        rehashStep();
        const std::uint64_t hash = hashBytes(key);
        if (Entry* found = findHashed(key, hash)) return {found, false};
        growIfNeeded();
        // During a resize new entries only go to the new table, so the old
        // one can only shrink.
        Table& table = rehashing() ? tables_[1] : tables_[0];
        Entry*& head = table.buckets[hash & table.mask];
        head = new Entry{head, hash, std::string(key), V{}};
        ++table.used;
        return {head, true};
    }

    // key may point into the entry being erased.
    bool erase(std::string_view key) {
        if (empty()) return false;
        rehashStep();
        const std::uint64_t hash = hashBytes(key);
        for (Table& table : tables_) {
            if (!table.buckets) continue;
            for (Entry** link = &table.buckets[hash & table.mask]; *link; link = &(*link)->next) {
                Entry* entry = *link;
                if (entry->hash != hash || entry->key != key) continue;
                *link = entry->next;
                --table.used;
                delete entry;
                shrinkIfSparse();
                return true;
            }
        }
        return false;
    }

    void clear() {
        for (Table& table : tables_) {
            for (std::size_t i = 0; i < table.count(); ++i) {
                for (Entry* entry = table.buckets[i]; entry;) {
                    Entry* next = entry->next;
                    delete entry;
                    entry = next;
                }
            }
            table = Table{};
        }
        moved_ = 0;
    }

    // f must not add or erase entries, but it may look them up: moving buckets
    // is suspended meanwhile, or the walk would miss what moves behind it.
    template <class F>
    void forEach(F&& f) const {
        const Pause pause(walks_);
        for (const Table& table : tables_) {
            for (std::size_t i = 0; i < table.count(); ++i) emitBucket(table, i, f);
        }
    }

    // Stateless cursor iteration: call with 0, then with each returned cursor
    // until it returns 0. Every entry present for the whole scan is reported at
    // least once even if the table is resized between calls.
    //
    // The cursor counts with its bits reversed (high bit first). When a table
    // doubles, bucket b splits into b and b + oldSize; counting from the high
    // bit visits those together, so finished buckets stay finished at any size.
    // (Algorithm by Pieter Noordhuis.)
    template <class F>
    std::uint64_t scan(std::uint64_t cursor, F&& f) const {
        if (empty()) return 0;
        const Table* small = &tables_[0];
        const Table* large = &tables_[1];
        if (!rehashing()) {
            emitBucket(*small, cursor & small->mask, f);
            return nextCursor(cursor, small->mask);
        }
        if (small->mask > large->mask) std::swap(small, large);
        emitBucket(*small, cursor & small->mask, f);
        do {
            emitBucket(*large, cursor & large->mask, f);
            cursor = nextCursor(cursor, large->mask);
        } while (cursor & (small->mask ^ large->mask));
        return cursor;
    }

    // Picks a random non-empty bucket, then a random entry in it. Entries in
    // long chains are slightly less likely, which is fine for sampling.
    Entry* randomEntry(Random& rng) {
        if (empty()) return nullptr;
        rehashStep();
        Entry* head = nullptr;
        while (head == nullptr) {
            // Skip the part of the old table that is known to be drained.
            const std::size_t live = bucketCount() - moved_;
            std::size_t i = moved_ + rng.below(live);
            const Table& table = i < tables_[0].count() ? tables_[0] : tables_[1];
            if (&table == &tables_[1]) i -= tables_[0].count();
            head = table.buckets[i];
        }
        std::size_t length = 0;
        for (Entry* e = head; e; e = e->next) ++length;
        for (std::size_t skip = rng.below(length); skip > 0; --skip) head = head->next;
        return head;
    }

    // Moves up to `buckets` non-empty buckets. Empty ones are cheap but not
    // free, so their number is capped too.
    void rehashStep(std::size_t buckets = 1) {
        if (!rehashing() || walks_ > 0) return;
        Table& from = tables_[0];
        Table& to = tables_[1];
        std::size_t emptyBudget = buckets * 10;
        while (buckets > 0 && from.used > 0) {
            Entry* entry = from.buckets[moved_];
            if (entry == nullptr) {
                ++moved_;
                if (--emptyBudget == 0) return;
                continue;
            }
            while (entry) {
                Entry* next = entry->next;
                Entry*& head = to.buckets[entry->hash & to.mask];
                entry->next = head;
                head = entry;
                --from.used;
                ++to.used;
                entry = next;
            }
            from.buckets[moved_++] = nullptr;
            --buckets;
        }
        if (from.used == 0) {
            tables_[0] = std::move(tables_[1]);
            tables_[1] = Table{};
            moved_ = 0;
        }
    }

private:
    static constexpr std::size_t kMinBuckets = 4;

    struct Pause {
        explicit Pause(int& count) : walks(count) { ++walks; }
        ~Pause() { --walks; }
        Pause(const Pause&) = delete;
        Pause& operator=(const Pause&) = delete;
        int& walks;
    };

    struct Table {
        struct Release {
            void operator()(Entry** p) const { releaseZeroed(p); }
        };
        std::unique_ptr<Entry*[], Release> buckets;
        std::size_t mask = 0;
        std::size_t used = 0;

        std::size_t count() const { return buckets ? mask + 1 : 0; }
        static Table withBuckets(std::size_t n) {
            Table table;
            table.buckets.reset(static_cast<Entry**>(allocateZeroed(n * sizeof(Entry*))));
            table.mask = n - 1;
            return table;
        }
    };

    static std::uint64_t reverseBits(std::uint64_t v) {
        v = ((v >> 1) & 0x5555555555555555ULL) | ((v & 0x5555555555555555ULL) << 1);
        v = ((v >> 2) & 0x3333333333333333ULL) | ((v & 0x3333333333333333ULL) << 2);
        v = ((v >> 4) & 0x0F0F0F0F0F0F0F0FULL) | ((v & 0x0F0F0F0F0F0F0F0FULL) << 4);
        return __builtin_bswap64(v);
    }

    static std::uint64_t nextCursor(std::uint64_t cursor, std::uint64_t mask) {
        return reverseBits(reverseBits(cursor | ~mask) + 1);
    }

    template <class F>
    static void emitBucket(const Table& table, std::size_t i, F&& f) {
        for (Entry* entry = table.buckets[i]; entry; entry = entry->next) f(*entry);
    }

    Entry* findHashed(std::string_view key, std::uint64_t hash) const {
        for (const Table& table : tables_) {
            if (!table.buckets) continue;
            for (Entry* entry = table.buckets[hash & table.mask]; entry; entry = entry->next) {
                if (entry->hash == hash && entry->key == key) return entry;
            }
        }
        return nullptr;
    }

    void growIfNeeded() {
        if (!tables_[0].buckets) {
            tables_[0] = Table::withBuckets(kMinBuckets);
        } else if (!rehashing() && tables_[0].used > tables_[0].mask) {
            startRehash(tables_[0].count() * 2);
        }
    }

    void shrinkIfSparse() {
        if (rehashing() || tables_[0].count() <= 4 * kMinBuckets) return;
        if (tables_[0].used * 8 < tables_[0].count()) {
            startRehash(std::max(kMinBuckets, std::bit_ceil(tables_[0].used + 1)));
        }
    }

    void startRehash(std::size_t buckets) {
        tables_[1] = Table::withBuckets(buckets);
        moved_ = 0;
        rehashStep();
    }

    Table tables_[2];        // [1] is only allocated while a resize is running
    std::size_t moved_ = 0;  // buckets of tables_[0] already drained
    mutable int walks_ = 0;  // calls of forEach that are running
};

}  // namespace mr
