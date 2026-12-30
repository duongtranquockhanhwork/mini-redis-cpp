#pragma once

#include <string_view>
#include <variant>

#include "ds/dict.hpp"
#include "ds/packed.hpp"

namespace mr {

// The value of a set key. Packed while small, like Hash.
class Set {
public:
    using Table = Dict<std::monostate>;
    static constexpr std::size_t kMaxPacked = 128;

    std::size_t size() const { return table_ ? table_->size() : packed_.count(); }
    bool empty() const { return size() == 0; }
    const Table* table() const { return table_.get(); }  // nullptr while packed
    const Packed& packed() const { return packed_; }

    bool contains(std::string_view member) {
        return table_ ? table_->find(member) != nullptr : packed_.find(member, 1) != Packed::npos;
    }

    // Returns true if the member is new.
    bool add(std::string_view member) {
        if (!table_) {
            if (packed_.find(member, 1) != Packed::npos) return false;
            if (member.size() <= Packed::kMaxItem && size() < kMaxPacked) {
                packed_.append(member);
                return true;
            }
            unpack();
        }
        return table_->findOrInsert(member).second;
    }

    bool erase(std::string_view member) {
        if (table_) return table_->erase(member);
        const std::size_t at = packed_.find(member, 1);
        if (at == Packed::npos) return false;
        packed_.erase(at, 1);
        return true;
    }

    // f(member) must not modify the set.
    template <class F>
    void forEach(F&& f) const {
        if (table_) {
            table_->forEach([&](const Table::Entry& entry) { f(std::string_view(entry.key)); });
            return;
        }
        for (std::size_t at = 0; at < packed_.end(); at = packed_.next(at)) f(packed_[at]);
    }

    // See Dict::scan.
    template <class F>
    std::uint64_t scan(std::uint64_t cursor, F&& f) const {
        if (!table_) {
            forEach(f);
            return 0;
        }
        return table_->scan(cursor, [&](const Table::Entry& entry) { f(std::string_view(entry.key)); });
    }

    // Must not be empty.
    std::string_view random(Random& rng) {
        if (table_) return table_->randomEntry(rng)->key;
        return packed_[packed_.skip(0, rng.below(size()))];
    }

private:
    void unpack() {
        auto table = std::make_unique<Table>();
        forEach([&](std::string_view member) { table->findOrInsert(member); });
        table_ = std::move(table);
        packed_ = Packed{};
    }

    Packed packed_;
    std::unique_ptr<Table> table_;
};

}  // namespace mr
