#include "commands/commands.hpp"

namespace mr {
namespace {

void sadd(Command& c) {
    Set* set = c.fetchOrCreate<Set>(c.args[1]);
    if (set == nullptr) return;
    std::int64_t added = 0;
    for (const auto member : c.args.subspan(2)) added += set->findOrInsert(member).second;
    c.changed = added > 0;
    reply::integer(c.out, added);
}

void srem(Command& c) {
    Set* set = nullptr;
    if (!c.fetch(c.args[1], set)) return;
    std::int64_t removed = 0;
    if (set) {
        for (const auto member : c.args.subspan(2)) removed += set->erase(member);
        c.eraseIfEmpty(c.args[1], *set);
    }
    c.changed = removed > 0;
    reply::integer(c.out, removed);
}

void sismember(Command& c) {
    Set* set = nullptr;
    if (c.fetch(c.args[1], set)) reply::integer(c.out, set && set->find(c.args[2]));
}

void scard(Command& c) {
    Set* set = nullptr;
    if (c.fetch(c.args[1], set)) reply::integer(c.out, set ? static_cast<std::int64_t>(set->size()) : 0);
}

// SMEMBERS is SINTER with one key.
void sinter(Command& c) {
    std::vector<Set*> sets;
    bool anyMissing = false;
    for (const auto key : c.args.subspan(1)) {
        Set* set = nullptr;
        if (!c.fetch(key, set)) return;
        anyMissing |= set == nullptr;
        sets.push_back(set);
    }
    if (anyMissing) return reply::array(c.out, 0);
    // Walk the smallest set and probe the others: O(smallest * keys).
    std::swap(sets.front(), *std::min_element(sets.begin(), sets.end(), [](const Set* a, const Set* b) {
                  return a->size() < b->size();
              }));
    std::vector<std::string_view> found;
    sets.front()->forEach([&](const Set::Entry& entry) {
        const auto contains = [&](Set* other) { return other == sets.front() || other->find(entry.key); };
        if (std::all_of(sets.begin() + 1, sets.end(), contains)) found.push_back(entry.key);
    });
    reply::array(c.out, found.size());
    for (const auto member : found) reply::bulk(c.out, member);
}

constexpr CommandSpec kSpecs[] = {
    {"sadd", -3, kWrite | kGrows, sadd}, {"srem", -3, kWrite, srem},     {"sismember", 3, kRead, sismember},
    {"scard", 2, kRead, scard},          {"smembers", 2, kRead, sinter}, {"sinter", -2, kRead, sinter},
};

}  // namespace

std::span<const CommandSpec> setCommands() { return kSpecs; }

}  // namespace mr
