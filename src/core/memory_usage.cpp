#include "core/memory_usage.hpp"

#include <algorithm>

namespace mr {
namespace {

constexpr std::size_t kSample = 100;

// What malloc really uses: eight bytes for itself, in steps of 16.
std::size_t block(std::size_t bytes) {
    return bytes == 0 ? 0 : std::max<std::size_t>((bytes + 8 + 15) / 16 * 16, 32);
}

// Short strings are stored inside the std::string object.
std::size_t text(std::size_t length) { return length <= 15 ? 0 : block(length + 1); }

// Adds up size(...) for the first elements and scales it to all of them.
template <class Collection, class Size>
std::size_t elements(const Collection& collection, Size size) {
    std::size_t seen = 0;
    std::size_t bytes = 0;
    std::uint64_t cursor = 0;
    do {
        cursor = collection.scan(cursor, [&](auto... parts) {
            ++seen;
            bytes += size(parts...);
        });
    } while (cursor != 0 && seen < kSample);
    return seen == 0 ? 0 : bytes * collection.size() / seen;
}

std::size_t valueUsage(const Object& object) {
    if (const auto* string = object.get<std::string>()) return text(string->capacity());
    if (const auto* list = object.get<List>()) {
        const std::size_t sample = std::min(list->size(), kSample);
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < sample; ++i) bytes += text((*list)[i].size());
        return block(sizeof(List)) + block(list->capacity() * sizeof(std::string)) +
               (sample == 0 ? 0 : bytes * list->size() / sample);
    }
    if (const auto* hash = object.get<Hash>()) {
        if (!hash->table()) return block(hash->packed().capacity());
        return block(sizeof(Hash::Table)) + block(hash->table()->bucketCount() * sizeof(void*)) +
               elements(*hash, [](std::string_view field, std::string_view value) {
                   return block(sizeof(Hash::Table::Entry)) + text(field.size()) + text(value.size());
               });
    }
    if (const auto* set = object.get<Set>()) {
        if (!set->table()) return block(set->packed().capacity());
        return block(sizeof(Set::Table)) + block(set->table()->bucketCount() * sizeof(void*)) +
               elements(*set, [](std::string_view member) {
                   return block(sizeof(Set::Table::Entry)) + text(member.size());
               });
    }
    const auto* zset = object.get<ZSet>();
    if (zset->isPacked()) return block(zset->packed().capacity());
    // A skip list node has 4/3 links on average.
    constexpr std::size_t kNode = sizeof(SkipList::Node) + sizeof(SkipList::Link) * 4 / 3;
    return block(zset->bucketCount() * sizeof(void*)) + elements(*zset, [](std::string_view member, double) {
               return block(sizeof(Dict<double>::Entry)) + text(member.size()) + block(kNode);
           });
}

}  // namespace

std::size_t memoryUsage(const Keyspace::Entry& entry) {
    return block(sizeof(Keyspace::Entry)) + text(entry.key.size()) + valueUsage(entry.value);
}

}  // namespace mr
