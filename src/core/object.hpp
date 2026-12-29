#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <variant>

#include "ds/dict.hpp"
#include "ds/ring_deque.hpp"
#include "ds/zset.hpp"

namespace mr {

using List = RingDeque<std::string>;
using Hash = Dict<std::string>;
using Set = Dict<std::monostate>;

// A value in the keyspace. Containers sit behind a pointer so that plain
// strings, by far the most common case, do not pay for the largest type.
class Object {
public:
    static constexpr std::uint32_t kNoExpiry = UINT32_MAX;

    template <class T>
    T* get() {
        if constexpr (std::is_same_v<T, std::string>) {
            return std::get_if<std::string>(&data_);
        } else {
            auto* pointer = std::get_if<std::unique_ptr<T>>(&data_);
            return pointer ? pointer->get() : nullptr;
        }
    }
    template <class T>
    const T* get() const {
        return const_cast<Object*>(this)->get<T>();
    }

    // Replaces the value with an empty T.
    template <class T>
    T& emplace() {
        if constexpr (std::is_same_v<T, std::string>) {
            return data_.template emplace<std::string>();
        } else {
            return *data_.template emplace<std::unique_ptr<T>>(std::make_unique<T>());
        }
    }

    const char* typeName() const {
        constexpr const char* kNames[] = {"string", "list", "hash", "set", "zset"};
        return kNames[data_.index()];
    }

    std::uint32_t lastUsed = 0;            // milliseconds, wraps after 49 days
    std::uint32_t expirySlot = kNoExpiry;  // position in ExpiryHeap

private:
    std::variant<std::string, std::unique_ptr<List>, std::unique_ptr<Hash>, std::unique_ptr<Set>,
                 std::unique_ptr<ZSet>>
        data_;
};

}  // namespace mr
