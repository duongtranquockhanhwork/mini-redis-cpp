#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <string_view>

namespace mr {

// Growable byte queue used for socket input, socket output and the AOF.
// Bytes are written at the back and consumed from the front. Unlike
// std::string it never zero-fills, so read(2) can write straight into it.
class Buffer {
public:
    std::size_t size() const { return end_ - begin_; }
    bool empty() const { return begin_ == end_; }
    std::size_t capacity() const { return capacity_; }
    const char* data() const { return data_.get() + begin_; }
    std::string_view view() const { return {data(), size()}; }

    // Returns space for at least n bytes; call commit() with the bytes used.
    char* prepare(std::size_t n) {
        if (capacity_ - end_ < n) makeRoom(n);
        return data_.get() + end_;
    }
    std::size_t writable() const { return capacity_ - end_; }
    void commit(std::size_t n) { end_ += n; }

    void append(std::string_view bytes) {
        if (bytes.empty()) return;
        std::memcpy(prepare(bytes.size()), bytes.data(), bytes.size());
        commit(bytes.size());
    }

    void consume(std::size_t n) {
        begin_ += n;
        if (begin_ == end_) clear();
    }

    void clear() {
        begin_ = end_ = 0;
        // One huge value should not pin its memory for the connection's life.
        if (capacity_ > kKeepWhenEmpty) {
            data_.reset();
            capacity_ = 0;
        }
    }

private:
    static constexpr std::size_t kKeepWhenEmpty = 256 * 1024;

    void makeRoom(std::size_t n) {
        const std::size_t used = size();
        // Slide down only when at least half the block is dead space, which
        // keeps the total cost of memmove linear in the bytes appended.
        if (begin_ >= used && capacity_ - used >= n) {
            if (used > 0) std::memmove(data_.get(), data_.get() + begin_, used);
        } else {
            const std::size_t grown = std::max({capacity_ * 2, used + n, std::size_t{512}});
            auto fresh = std::make_unique_for_overwrite<char[]>(grown);
            if (used > 0) std::memcpy(fresh.get(), data_.get() + begin_, used);
            data_ = std::move(fresh);
            capacity_ = grown;
        }
        begin_ = 0;
        end_ = used;
    }

    std::unique_ptr<char[]> data_;
    std::size_t capacity_ = 0;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
};

}  // namespace mr
