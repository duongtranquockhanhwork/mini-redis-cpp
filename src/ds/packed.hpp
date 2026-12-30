#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>

namespace mr {

// A short list of short strings in one block of memory: a length byte, the
// bytes, the next length byte, and so on.
//
// Small collections use it instead of a hash table or a skip list. Finding an
// item means walking from the start, but a hundred short items fit in a few
// cache lines, and none of them needs its own allocation, pointers or hash.
//
// Items are addressed by the offset of their length byte. Every change
// invalidates offsets and views.
class Packed {
public:
    static constexpr std::size_t kMaxItem = 64;    // longer strings go elsewhere
    static constexpr std::size_t kMaxItems = 256;  // so the block stays below 64 KB
    static constexpr std::size_t npos = SIZE_MAX;

    std::size_t count() const { return count_; }
    std::size_t capacity() const { return capacity_; }
    std::size_t end() const { return size_; }
    std::size_t next(std::size_t at) const { return at + 1 + length(at); }
    std::size_t skip(std::size_t at, std::size_t items) const {
        while (items-- > 0) at = next(at);
        return at;
    }
    std::string_view operator[](std::size_t at) const { return {bytes_.get() + at + 1, length(at)}; }

    // Looks at every `stride`-th item only, e.g. at the fields of a list that
    // alternates between fields and values.
    std::size_t find(std::string_view item, std::size_t stride) const {
        for (std::size_t at = 0; at < size_; at = skip(at, stride)) {
            if ((*this)[at] == item) return at;
        }
        return npos;
    }

    // item may point into this list.
    void insert(std::size_t at, std::string_view item) {
        std::array<char, kMaxItem> copy;
        std::memcpy(copy.data(), item.data(), item.size());
        const std::size_t added = 1 + item.size();
        reserve(size_ + added);
        char* const place = bytes_.get() + at;
        std::memmove(place + added, place, size_ - at);
        *place = static_cast<char>(item.size());
        std::memcpy(place + 1, copy.data(), item.size());
        size_ = static_cast<std::uint16_t>(size_ + added);
        ++count_;
    }
    void append(std::string_view item) { insert(size_, item); }

    void erase(std::size_t at, std::size_t items) {
        const std::size_t from = skip(at, items);
        std::memmove(bytes_.get() + at, bytes_.get() + from, size_ - from);
        size_ = static_cast<std::uint16_t>(size_ - (from - at));
        count_ = static_cast<std::uint16_t>(count_ - items);
    }

    void replace(std::size_t at, std::string_view item) {
        if (item.size() == length(at)) {
            std::memmove(bytes_.get() + at + 1, item.data(), item.size());
        } else {
            insert(at, item);
            erase(next(at), 1);
        }
    }

private:
    std::size_t length(std::size_t at) const { return static_cast<unsigned char>(bytes_[at]); }

    void reserve(std::size_t needed) {
        if (needed <= capacity_) return;
        // A quarter of slack, and what the allocator would round up to anyway.
        const std::size_t capacity = ((needed + needed / 4 + 8 + 15) & ~std::size_t{15}) - 8;
        auto fresh = std::make_unique_for_overwrite<char[]>(capacity);
        if (size_ > 0) std::memcpy(fresh.get(), bytes_.get(), size_);
        bytes_ = std::move(fresh);
        capacity_ = static_cast<std::uint16_t>(capacity);
    }

    std::unique_ptr<char[]> bytes_;
    std::uint16_t size_ = 0;
    std::uint16_t capacity_ = 0;
    std::uint16_t count_ = 0;
};

}  // namespace mr
