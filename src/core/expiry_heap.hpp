#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "core/object.hpp"

namespace mr {

// Binary min-heap of keys that have a TTL, ordered by deadline. Each object
// remembers its slot, so changing or removing a TTL is O(log n) without a
// search. The top is the next key to expire, which tells the event loop
// exactly how long it may sleep.
class ExpiryHeap {
public:
    using Entry = Dict<Object>::Entry;
    struct Item {
        std::int64_t deadline;  // unix time in milliseconds
        Entry* entry;
    };

    std::size_t size() const { return items_.size(); }
    bool empty() const { return items_.empty(); }
    const Item& top() const { return items_.front(); }
    const Item& operator[](std::size_t i) const { return items_[i]; }

    std::optional<std::int64_t> deadline(const Entry& entry) const {
        if (entry.value.expirySlot == Object::kNoExpiry) return std::nullopt;
        return items_[entry.value.expirySlot].deadline;
    }

    void set(Entry& entry, std::int64_t deadline) {
        std::size_t slot = entry.value.expirySlot;
        if (slot == Object::kNoExpiry) {
            slot = items_.size();
            items_.push_back({deadline, &entry});
            entry.value.expirySlot = static_cast<std::uint32_t>(slot);
        } else {
            items_[slot].deadline = deadline;
        }
        siftDown(siftUp(slot));
    }

    bool remove(Entry& entry) {
        const std::size_t slot = entry.value.expirySlot;
        if (slot == Object::kNoExpiry) return false;
        entry.value.expirySlot = Object::kNoExpiry;
        const Item last = items_.back();
        items_.pop_back();
        if (slot < items_.size()) {
            place(slot, last);
            siftDown(siftUp(slot));
        }
        return true;
    }

    void clear() { items_.clear(); }

private:
    void place(std::size_t slot, const Item& item) {
        items_[slot] = item;
        item.entry->value.expirySlot = static_cast<std::uint32_t>(slot);
    }

    std::size_t siftUp(std::size_t slot) {
        const Item item = items_[slot];
        while (slot > 0) {
            const std::size_t parent = (slot - 1) / 2;
            if (items_[parent].deadline <= item.deadline) break;
            place(slot, items_[parent]);
            slot = parent;
        }
        place(slot, item);
        return slot;
    }

    void siftDown(std::size_t slot) {
        const Item item = items_[slot];
        for (;;) {
            std::size_t child = 2 * slot + 1;
            if (child >= items_.size()) break;
            if (child + 1 < items_.size() && items_[child + 1].deadline < items_[child].deadline) ++child;
            if (item.deadline <= items_[child].deadline) break;
            place(slot, items_[child]);
            slot = child;
        }
        place(slot, item);
    }

    std::vector<Item> items_;
};

}  // namespace mr
