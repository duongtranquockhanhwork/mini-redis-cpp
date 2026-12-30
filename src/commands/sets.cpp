#include "commands/commands.hpp"

namespace mr {
namespace {

void sadd(Command& c) {
    Set* set = c.fetchOrCreate<Set>(c.args[1]);
    if (set == nullptr) return;
    std::int64_t added = 0;
    for (const auto member : c.args.subspan(2)) added += set->add(member);
    if (added > 0) c.changed(c.args[1]);
    c.reply.integer(added);
}

void srem(Command& c) {
    Set* set = nullptr;
    if (!c.fetch(c.args[1], set)) return;
    std::int64_t removed = 0;
    if (set) {
        for (const auto member : c.args.subspan(2)) removed += set->erase(member);
        c.eraseIfEmpty(c.args[1], *set);
    }
    if (removed > 0) c.changed(c.args[1]);
    c.reply.integer(removed);
}

void smove(Command& c) {
    const auto from = c.args[1];
    const auto to = c.args[2];
    const auto member = c.args[3];
    Set* source = nullptr;
    Set* target = nullptr;
    if (!c.fetch(from, source)) return;
    if (source == nullptr) return c.reply.integer(0);
    if (!c.fetch(to, target)) return;
    if (!source->contains(member)) return c.reply.integer(0);
    if (from != to) {
        source->erase(member);
        c.changed(from);
        if ((target ? target : c.fetchOrCreate<Set>(to))->add(member)) c.changed(to);
        c.eraseIfEmpty(from, *source);
    }
    c.reply.integer(1);
}

void smembers(Command& c) {
    Set* set = nullptr;
    if (!c.fetch(c.args[1], set)) return;
    c.reply.set(set ? set->size() : 0);
    if (set) set->forEach([&](std::string_view member) { c.reply.bulk(member); });
}

void sismember(Command& c) {
    Set* set = nullptr;
    if (c.fetch(c.args[1], set)) c.reply.integer(set && set->contains(c.args[2]));
}

void smismember(Command& c) {
    Set* set = nullptr;
    if (!c.fetch(c.args[1], set)) return;
    c.reply.array(c.args.size() - 2);
    for (const auto member : c.args.subspan(2)) c.reply.integer(set && set->contains(member));
}

void scard(Command& c) {
    Set* set = nullptr;
    if (c.fetch(c.args[1], set)) c.reply.integer(set ? set->size() : 0);
}

void srandmember(Command& c) {
    if (c.args.size() > 3) return void(c.syntaxError());
    std::int64_t count = 1;
    if (c.args.size() == 3 && !parseRandomCount(c, c.args[2], count)) return;
    Set* set = nullptr;
    if (!c.fetch(c.args[1], set)) return;
    if (c.args.size() == 2) return set ? c.reply.bulk(set->random(c.db.random())) : c.reply.null();
    if (set == nullptr) return c.reply.array(0);
    const auto picked = pickRandom(c.db.random(), *set, count);
    c.reply.array(picked.size());
    for (const auto member : picked) c.reply.bulk(member);
}

void spop(Command& c) {
    if (c.args.size() > 3) return void(c.syntaxError());
    const bool withCount = c.args.size() == 3;
    std::int64_t count = 1;
    if (withCount && !c.parsePositive(c.args[2], count)) return;
    const auto key = c.args[1];
    Set* set = nullptr;
    if (!c.fetch(key, set)) return;
    if (set == nullptr) return withCount ? c.reply.set(0) : c.reply.null();

    // A replay would pick other members, so the log names the chosen ones.
    c.logAs = {"SREM", std::string(key)};
    for (const auto member : pickRandom(c.db.random(), *set, count)) c.logAs.emplace_back(member);
    const std::size_t taken = c.logAs.size() - 2;
    if (withCount) c.reply.set(taken);
    for (std::size_t i = 2; i < c.logAs.size(); ++i) {
        c.reply.bulk(c.logAs[i]);
        set->erase(c.logAs[i]);
    }
    if (set->empty()) c.logAs = {"DEL", std::string(key)};
    if (taken > 0) c.changed(key);
    c.eraseIfEmpty(key, *set);
}

// The sets at the given keys; nullptr for missing ones.
bool fetchAll(Command& c, Args keys, std::vector<Set*>& sets) {
    for (const auto key : keys) {
        Set* set = nullptr;
        if (!c.fetch(key, set)) return false;
        sets.push_back(set);
    }
    return true;
}

// Calls f(member) for every member that is in all sets, until it returns false.
template <class F>
void forEachCommon(std::vector<Set*> sets, F f) {
    if (std::find(sets.begin(), sets.end(), nullptr) != sets.end()) return;
    // Walk the smallest set and look into the others: O(smallest * keys).
    std::sort(sets.begin(), sets.end(), [](const Set* a, const Set* b) { return a->size() < b->size(); });
    bool more = true;
    sets[0]->forEach([&](std::string_view member) {
        const auto contains = [&](Set* other) { return other == sets[0] || other->contains(member); };
        if (more && std::all_of(sets.begin() + 1, sets.end(), contains)) more = f(member);
    });
}

using Combine = Set (*)(const std::vector<Set*>&);

Set intersection(const std::vector<Set*>& sets) {
    Set result;
    forEachCommon(sets, [&](std::string_view member) {
        result.add(member);
        return true;
    });
    return result;
}

Set unionOf(const std::vector<Set*>& sets) {
    Set result;
    for (const Set* set : sets) {
        if (set) set->forEach([&](std::string_view member) { result.add(member); });
    }
    return result;
}

// The members of the first set that are in none of the others.
Set difference(const std::vector<Set*>& sets) {
    Set result;
    if (sets[0] == nullptr) return result;
    sets[0]->forEach([&](std::string_view member) {
        const auto contains = [&](Set* other) { return other && other->contains(member); };
        if (std::none_of(sets.begin() + 1, sets.end(), contains)) result.add(member);
    });
    return result;
}

void combine(Command& c, Combine how) {
    std::vector<Set*> sets;
    if (!fetchAll(c, c.args.subspan(1), sets)) return;
    const Set result = how(sets);
    c.reply.set(result.size());
    result.forEach([&](std::string_view member) { c.reply.bulk(member); });
}

void combineAndStore(Command& c, Combine how) {
    std::vector<Set*> sets;
    if (!fetchAll(c, c.args.subspan(2), sets)) return;
    Set result = how(sets);
    c.reply.integer(result.size());
    c.storeResult(c.args[1], std::move(result));
}

void sinter(Command& c) { combine(c, intersection); }
void sunion(Command& c) { combine(c, unionOf); }
void sdiff(Command& c) { combine(c, difference); }
void sinterstore(Command& c) { combineAndStore(c, intersection); }
void sunionstore(Command& c) { combineAndStore(c, unionOf); }
void sdiffstore(Command& c) { combineAndStore(c, difference); }

void sintercard(Command& c) {
    Args keys;
    if (!parseKeyCount(c, 1, keys)) return;
    std::int64_t limit = 0;
    for (std::size_t i = 2 + keys.size(); i < c.args.size(); i += 2) {
        if (!equalsIgnoreCase(c.args[i], "limit") || i + 1 >= c.args.size()) return void(c.syntaxError());
        const auto value = parseInt(c.args[i + 1]);
        if (!value || *value < 0) return void(c.fail("ERR LIMIT can't be negative"));
        limit = *value;
    }
    std::vector<Set*> sets;
    if (!fetchAll(c, keys, sets)) return;
    std::int64_t count = 0;
    forEachCommon(sets, [&](std::string_view) { return ++count != limit; });
    c.reply.integer(count);
}

void sscan(Command& c) {
    ScanRequest request;
    Set* set = nullptr;
    if (!request.parse(c, 2, false) || !c.fetch(c.args[1], set)) return;
    std::vector<std::string_view> found;
    std::size_t visited = 0;
    request.run(visited, [&](std::uint64_t cursor) -> std::uint64_t {
        if (set == nullptr) return 0;
        return set->scan(cursor, [&](std::string_view member) {
            ++visited;
            if (globMatch(request.pattern, member)) found.push_back(member);
        });
    });
    request.reply(c, found);
}

constexpr CommandSpec kSpecs[] = {
    {"sadd", -3, kStore, sadd, "key member [member ...]", "Adds members to a set"},
    {"srem", -3, kWrite, srem, "key member [member ...]", "Removes members from a set"},
    {"smove", 4, kStore, smove, "source destination member", "Moves a member to another set"},
    {"smembers", 2, kRead, smembers, "key", "All members of a set"},
    {"sismember", 3, kRead, sismember, "key member", "Whether something is in a set"},
    {"smismember", -3, kRead, smismember, "key member [member ...]", "Whether several things are in a set"},
    {"scard", 2, kRead, scard, "key", "The number of members of a set"},
    {"srandmember", -2, kRead, srandmember, "key [count]", "Random members of a set"},
    {"spop", -2, kWrite, spop, "key [count]", "Takes random members out of a set"},
    {"sinter", -2, kRead, sinter, "key [key ...]", "Members that all the sets have"},
    {"sinterstore", -3, kStore, sinterstore, "destination key [key ...]", "Stores the result of SINTER"},
    {"sintercard", -3, kRead, sintercard, "numkeys key [key ...] [LIMIT limit]",
     "Counts the result of SINTER"},
    {"sunion", -2, kRead, sunion, "key [key ...]", "Members that any of the sets has"},
    {"sunionstore", -3, kStore, sunionstore, "destination key [key ...]", "Stores the result of SUNION"},
    {"sdiff", -2, kRead, sdiff, "key [key ...]", "Members of the first set that are in no other"},
    {"sdiffstore", -3, kStore, sdiffstore, "destination key [key ...]", "Stores the result of SDIFF"},
    {"sscan", -3, kRead, sscan, "key cursor [MATCH pattern] [COUNT count]",
     "Walks through a set in small steps"},
};

}  // namespace

std::span<const CommandSpec> setCommands() { return kSpecs; }

}  // namespace mr
