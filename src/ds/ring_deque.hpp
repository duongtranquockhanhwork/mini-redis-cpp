#pragma once

#include <cstddef>
#include <utility>
#include <vector>

namespace mr {

// Double-ended queue on one circular array: O(1) push/pop at both ends and
// O(1) indexing. Capacity is a power of two so wrapping is a bit mask.
template <class T>
class RingDeque {
public:
    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    std::size_t capacity() const { return slots_.size(); }

    T& operator[](std::size_t i) { return slots_[(head_ + i) & (slots_.size() - 1)]; }
    const T& operator[](std::size_t i) const { return slots_[(head_ + i) & (slots_.size() - 1)]; }

    void pushBack(T value) {
        reserveOne();
        ++size_;
        (*this)[size_ - 1] = std::move(value);
    }

    void pushFront(T value) {
        reserveOne();
        head_ = (head_ + slots_.size() - 1) & (slots_.size() - 1);
        ++size_;
        (*this)[0] = std::move(value);
    }

    T popFront() {
        T out = std::exchange((*this)[0], T{});
        head_ = (head_ + 1) & (slots_.size() - 1);
        --size_;
        shrinkIfSparse();
        return out;
    }

    T popBack() {
        T out = std::exchange((*this)[size_ - 1], T{});
        --size_;
        shrinkIfSparse();
        return out;
    }

    // Moves whichever side of the position is shorter.
    void insertAt(std::size_t index, T value) {
        if (index < size_ / 2) {
            pushFront(std::move(value));
            for (std::size_t i = 0; i < index; ++i) std::swap((*this)[i], (*this)[i + 1]);
        } else {
            pushBack(std::move(value));
            for (std::size_t i = size_ - 1; i > index; --i) std::swap((*this)[i], (*this)[i - 1]);
        }
    }

    // Keeps [from, from + count) and drops the rest.
    void keepRange(std::size_t from, std::size_t count) {
        while (size_ > from + count) popBack();
        while (size_ > count) popFront();
    }

    // Removes up to `limit` elements matching pred, walking from the front or
    // from the back. Returns how many were removed.
    template <class Pred>
    std::size_t removeIf(Pred pred, std::size_t limit, bool fromBack) {
        std::size_t removed = 0;
        std::size_t kept = 0;
        const auto at = [&](std::size_t i) -> T& { return (*this)[fromBack ? size_ - 1 - i : i]; };
        for (std::size_t i = 0; i < size_; ++i) {
            if (removed < limit && pred(at(i))) {
                ++removed;
            } else {
                if (kept != i) at(kept) = std::move(at(i));
                ++kept;
            }
        }
        for (std::size_t i = 0; i < removed; ++i) fromBack ? popFront() : popBack();
        return removed;
    }

private:
    static constexpr std::size_t kMinCapacity = 4;

    void reserveOne() {
        if (size_ == slots_.size()) relocate(slots_.empty() ? kMinCapacity : slots_.size() * 2);
    }

    // Shrinking at a quarter full (not half) avoids resizing back and forth
    // when pushes and pops alternate around the boundary.
    void shrinkIfSparse() {
        if (slots_.size() > kMinCapacity && size_ * 4 <= slots_.size()) relocate(slots_.size() / 2);
    }

    void relocate(std::size_t capacity) {
        std::vector<T> fresh(capacity);
        for (std::size_t i = 0; i < size_; ++i) fresh[i] = std::move((*this)[i]);
        slots_ = std::move(fresh);
        head_ = 0;
    }

    std::vector<T> slots_;
    std::size_t head_ = 0;
    std::size_t size_ = 0;
};

}  // namespace mr
