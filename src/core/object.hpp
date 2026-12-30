#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <variant>

#include "ds/hash.hpp"
#include "ds/ring_deque.hpp"
#include "ds/set.hpp"
#include "ds/zset.hpp"

namespace mr {

using List = RingDeque<std::string>;

// A value in the keyspace. Everything is as small as a std::string or sits
// behind a pointer, so that plain strings, by far the most common case, do not
// pay for the larger types.
class Object {
public:
    static constexpr std::uint32_t kNoExpiry = UINT32_MAX;

    template <class T>
    T* get() {
        if constexpr (std::is_same_v<T, List>) {
            auto* pointer = std::get_if<std::unique_ptr<List>>(&data_);
            return pointer ? pointer->get() : nullptr;
        } else {
            return std::get_if<T>(&data_);
        }
    }
    template <class T>
    const T* get() const {
        return const_cast<Object*>(this)->get<T>();
    }

    // Replaces the value with an empty T.
    template <class T>
    T& emplace() {
        if constexpr (std::is_same_v<T, List>) {
            return *data_.template emplace<std::unique_ptr<List>>(std::make_unique<List>());
        } else {
            return data_.template emplace<T>();
        }
    }

    const char* typeName() const {
        constexpr const char* kNames[] = {"string", "list", "hash", "set", "zset"};
        return kNames[data_.index()];
    }

    std::uint32_t lastUsed = 0;            // milliseconds, wraps after 49 days
    std::uint32_t expirySlot = kNoExpiry;  // position in ExpiryHeap

private:
    std::variant<std::string, std::unique_ptr<List>, Hash, Set, ZSet> data_;
    static_assert(sizeof(Hash) <= sizeof(std::string) && sizeof(Set) <= sizeof(std::string) &&
                  sizeof(ZSet) <= sizeof(std::string));
};

}  // namespace mr
