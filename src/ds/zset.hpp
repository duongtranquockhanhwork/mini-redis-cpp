#pragma once

#include <bit>
#include <optional>
#include <string>
#include <string_view>

#include "ds/dict.hpp"
#include "ds/packed.hpp"
#include "ds/skip_list.hpp"

namespace mr {

// The value of a sorted set key: members ordered by (score, member).
//
// Packed while small, like Hash, with the items kept in order. After that a
// dict answers "what is this member's score" in O(1) and a skip list answers
// ordered queries in O(log n). Each member's bytes are stored once, in the dict
// entry; skip-list nodes hold a view of them.
//
// Every range is expressed in positions: 0 is the lowest member.
class ZSet {
public:
    static constexpr std::size_t kMaxPacked = Packed::kMaxItems / 2;

    std::size_t size() const { return table_ ? table_->scores.size() : packed_.count() / 2; }
    bool empty() const { return size() == 0; }
    bool isPacked() const { return table_ == nullptr; }
    std::size_t bucketCount() const { return table_ ? table_->scores.bucketCount() : 0; }
    const Packed& packed() const { return packed_; }

    std::optional<double> score(std::string_view member) {
        if (table_) {
            auto* entry = table_->scores.find(member);
            return entry ? std::optional(entry->value) : std::nullopt;
        }
        const std::size_t at = packed_.find(member, 2);
        return at == Packed::npos ? std::nullopt : std::optional(packedScore(at));
    }

    // Returns true if the member was added, false if it already existed.
    bool set(std::string_view member, double score) {
        if (!table_) {
            const std::size_t at = packed_.find(member, 2);
            const bool isNew = at == Packed::npos;
            if (!isNew) {
                if (packedScore(at) == score) return false;
                packed_.erase(at, 2);
            }
            if (member.size() <= Packed::kMaxItem && size() < kMaxPacked) {
                insertPacked(member, score);
                return isNew;
            }
            unpack();
        }
        auto [entry, added] = table_->scores.findOrInsert(member);
        if (!added) {
            if (entry->value == score) return false;
            table_->order.erase(entry->value, entry->key);
        }
        entry->value = score;
        table_->order.insert(score, entry->key);
        return added;
    }

    bool erase(std::string_view member) {
        if (!table_) {
            const std::size_t at = packed_.find(member, 2);
            if (at != Packed::npos) packed_.erase(at, 2);
            return at != Packed::npos;
        }
        auto* entry = table_->scores.find(member);
        if (entry == nullptr) return false;
        // Skip list first: its node points at the bytes the dict owns.
        table_->order.erase(entry->value, entry->key);
        return table_->scores.erase(entry->key);
    }

    void eraseRange(std::size_t first, std::size_t count) {
        if (!table_) return packed_.erase(packed_.skip(0, 2 * first), 2 * count);
        SkipList::Node* node = table_->order.at(first);
        for (; count > 0; --count) {
            SkipList::Node* next = node->next();
            erase(std::string(node->member));
            node = next;
        }
    }

    std::optional<std::size_t> rank(std::string_view member) {
        const auto own = score(member);
        if (!own) return std::nullopt;
        return countWhile([&](std::string_view other, double otherScore) {
            return SkipList::before(otherScore, other, *own, member);
        });
    }

    // How many members from the start satisfy pred(member, score). It must be
    // true for some first members and false for all the rest.
    template <class Pred>
    std::size_t countWhile(Pred pred) const {
        if (table_) {
            return table_->order.countWhile(
                [&](const SkipList::Node& node) { return pred(node.member, node.score); });
        }
        std::size_t count = 0;
        for (std::size_t at = 0; at < packed_.end() && pred(packed_[at], packedScore(at)); ++count) {
            at = packed_.skip(at, 2);
        }
        return count;
    }

    // Calls f(member, score) for `count` members starting at position `first`,
    // walking up or (reverse) down. f must not modify the sorted set.
    template <class F>
    void visit(std::size_t first, std::size_t count, bool reverse, F&& f) const {
        if (count == 0) return;
        if (table_) {
            SkipList::Node* node = table_->order.at(first);
            for (; count > 0; --count) {
                f(node->member, node->score);
                node = reverse ? node->prev : node->next();
            }
            return;
        }
        if (!reverse) {
            std::size_t at = packed_.skip(0, 2 * first);
            for (; count > 0; --count, at = packed_.skip(at, 2)) f(packed_[at], packedScore(at));
            return;
        }
        // Items can only be walked forwards, so remember where they start.
        std::array<std::uint16_t, kMaxPacked> starts;
        std::size_t at = 0;
        for (std::size_t i = 0; i <= first; ++i, at = packed_.skip(at, 2)) {
            starts[i] = static_cast<std::uint16_t>(at);
        }
        for (; count > 0; --count, --first) f(packed_[starts[first]], packedScore(starts[first]));
    }

    template <class F>
    void forEach(F&& f) const {
        visit(0, size(), false, f);
    }

    // See Dict::scan.
    template <class F>
    std::uint64_t scan(std::uint64_t cursor, F&& f) const {
        if (!table_) {
            forEach(f);
            return 0;
        }
        return table_->scores.scan(cursor,
                                   [&](const auto& entry) { f(std::string_view(entry.key), entry.value); });
    }

    // Must not be empty.
    std::pair<std::string_view, double> random(Random& rng) {
        if (table_) {
            auto* entry = table_->scores.randomEntry(rng);
            return {entry->key, entry->value};
        }
        const std::size_t at = packed_.skip(0, 2 * rng.below(size()));
        return {packed_[at], packedScore(at)};
    }

private:
    struct Table {
        Dict<double> scores;
        SkipList order;
    };

    // Scores are stored as their eight bytes.
    double packedScore(std::size_t memberAt) const {
        std::uint64_t bits = 0;
        std::memcpy(&bits, packed_[packed_.next(memberAt)].data(), sizeof bits);
        return std::bit_cast<double>(bits);
    }
    static std::array<char, 8> scoreBytes(double score) { return std::bit_cast<std::array<char, 8>>(score); }

    void insertPacked(std::string_view member, double score) {
        std::size_t at = 0;
        while (at < packed_.end() && SkipList::before(packedScore(at), packed_[at], score, member)) {
            at = packed_.skip(at, 2);
        }
        const auto bytes = scoreBytes(score);
        packed_.insert(at, {bytes.data(), bytes.size()});
        packed_.insert(at, member);
    }

    void unpack() {
        auto table = std::make_unique<Table>();
        forEach([&](std::string_view member, double score) {
            auto* entry = table->scores.findOrInsert(member).first;
            entry->value = score;
            table->order.insert(score, entry->key);
        });
        table_ = std::move(table);
        packed_ = Packed{};
    }

    Packed packed_;  // member, score, member, score, ... in order
    std::unique_ptr<Table> table_;
};

}  // namespace mr
