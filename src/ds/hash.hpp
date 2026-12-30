#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "ds/dict.hpp"
#include "ds/packed.hpp"

namespace mr {

// The value of a hash key: a map from fields to values.
//
// It starts as one packed block and becomes a hash table when it gets a long
// string or more than kMaxPacked fields. It never goes back: a collection that
// was large once will probably be large again.
class Hash {
public:
    using Table = Dict<std::string>;
    static constexpr std::size_t kMaxPacked = Packed::kMaxItems / 2;

    std::size_t size() const { return table_ ? table_->size() : packed_.count() / 2; }
    bool empty() const { return size() == 0; }
    const Table* table() const { return table_.get(); }  // nullptr while packed
    const Packed& packed() const { return packed_; }

    // The view is valid until the next change.
    std::optional<std::string_view> get(std::string_view field) {
        if (table_) {
            auto* entry = table_->find(field);
            return entry ? std::optional<std::string_view>(entry->value) : std::nullopt;
        }
        const std::size_t at = packed_.find(field, 2);
        return at == Packed::npos ? std::nullopt : std::optional(packed_[packed_.next(at)]);
    }

    // Returns true if the field is new.
    bool set(std::string_view field, std::string_view value) {
        if (!table_) {
            const std::size_t at = packed_.find(field, 2);
            const bool isNew = at == Packed::npos;
            const bool fits = field.size() <= Packed::kMaxItem && value.size() <= Packed::kMaxItem;
            if (fits && !isNew) {
                packed_.replace(packed_.next(at), value);
                return false;
            }
            if (fits && size() < kMaxPacked) {
                packed_.append(field);
                packed_.append(value);
                return true;
            }
            unpack();
        }
        auto [entry, isNew] = table_->findOrInsert(field);
        entry->value = value;
        return isNew;
    }

    bool erase(std::string_view field) {
        if (table_) return table_->erase(field);
        const std::size_t at = packed_.find(field, 2);
        if (at == Packed::npos) return false;
        packed_.erase(at, 2);
        return true;
    }

    // f(field, value) must not modify the hash.
    template <class F>
    void forEach(F&& f) const {
        if (table_) {
            table_->forEach([&](const Table::Entry& entry) {
                f(std::string_view(entry.key), std::string_view(entry.value));
            });
            return;
        }
        for (std::size_t at = 0; at < packed_.end(); at = packed_.skip(at, 2)) {
            f(packed_[at], packed_[packed_.next(at)]);
        }
    }

    // See Dict::scan. A packed hash is small enough to report at once.
    template <class F>
    std::uint64_t scan(std::uint64_t cursor, F&& f) const {
        if (!table_) {
            forEach(f);
            return 0;
        }
        return table_->scan(cursor, [&](const Table::Entry& entry) {
            f(std::string_view(entry.key), std::string_view(entry.value));
        });
    }

    // Must not be empty.
    std::pair<std::string_view, std::string_view> random(Random& rng) {
        if (table_) {
            auto* entry = table_->randomEntry(rng);
            return {entry->key, entry->value};
        }
        const std::size_t at = packed_.skip(0, 2 * rng.below(size()));
        return {packed_[at], packed_[packed_.next(at)]};
    }

private:
    void unpack() {
        auto table = std::make_unique<Table>();
        forEach([&](std::string_view field, std::string_view value) {
            table->findOrInsert(field).first->value = value;
        });
        table_ = std::move(table);
        packed_ = Packed{};
    }

    Packed packed_;  // field, value, field, value, ...
    std::unique_ptr<Table> table_;
};

}  // namespace mr
