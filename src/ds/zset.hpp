#pragma once

#include <optional>
#include <string_view>

#include "ds/dict.hpp"
#include "ds/skip_list.hpp"

namespace mr {

// Sorted set: the dict answers "what is this member's score" in O(1), the skip
// list answers ordered queries in O(log n). Each member's bytes are stored
// once, in the dict entry; skip-list nodes hold a view of them.
class ZSet {
public:
    std::size_t size() const { return scores_.size(); }
    bool empty() const { return scores_.empty(); }
    const SkipList& order() const { return order_; }

    std::optional<double> score(std::string_view member) {
        auto* entry = scores_.find(member);
        if (entry == nullptr) return std::nullopt;
        return entry->value;
    }

    // Returns true if the member was added, false if it already existed.
    bool set(std::string_view member, double score) {
        auto [entry, added] = scores_.findOrInsert(member);
        if (!added) {
            if (entry->value == score) return false;
            order_.erase(entry->value, entry->key);
        }
        entry->value = score;
        order_.insert(score, entry->key);
        return added;
    }

    bool erase(std::string_view member) {
        auto* entry = scores_.find(member);
        if (entry == nullptr) return false;
        // Skip list first: its node points at the bytes the dict owns.
        order_.erase(entry->value, entry->key);
        return scores_.erase(entry->key);
    }

    std::optional<std::size_t> rank(std::string_view member) {
        auto* entry = scores_.find(member);
        if (entry == nullptr) return std::nullopt;
        return order_.rank(entry->value, entry->key);
    }

private:
    Dict<double> scores_;
    SkipList order_;
};

}  // namespace mr
