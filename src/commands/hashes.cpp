#include "commands/commands.hpp"

namespace mr {
namespace {

void hsetWith(Command& c, bool replyOk) {
    if (c.args.size() % 2 != 0) {
        c.fail("ERR wrong number of arguments for '" + toLower(c.args[0]) + "' command");
        return;
    }
    Hash* hash = c.fetchOrCreate<Hash>(c.args[1]);
    if (hash == nullptr) return;
    std::int64_t added = 0;
    for (std::size_t i = 2; i < c.args.size(); i += 2) {
        auto [entry, isNew] = hash->findOrInsert(c.args[i]);
        entry->value = c.args[i + 1];
        added += isNew;
    }
    c.changed = true;
    replyOk ? reply::ok(c.out) : reply::integer(c.out, added);
}

void hset(Command& c) { hsetWith(c, false); }
void hmset(Command& c) { hsetWith(c, true); }

void hsetnx(Command& c) {
    Hash* hash = c.fetchOrCreate<Hash>(c.args[1]);
    if (hash == nullptr) return;
    auto [entry, isNew] = hash->findOrInsert(c.args[2]);
    if (isNew) entry->value = c.args[3];
    c.changed = isNew;
    reply::integer(c.out, isNew);
}

void replyField(Command& c, Hash* hash, std::string_view field) {
    auto* entry = hash ? hash->find(field) : nullptr;
    entry ? reply::bulk(c.out, entry->value) : reply::null(c.out);
}

void hget(Command& c) {
    Hash* hash = nullptr;
    if (c.fetch(c.args[1], hash)) replyField(c, hash, c.args[2]);
}

void hmget(Command& c) {
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    reply::array(c.out, c.args.size() - 2);
    for (const auto field : c.args.subspan(2)) replyField(c, hash, field);
}

void hdel(Command& c) {
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    std::int64_t removed = 0;
    if (hash) {
        for (const auto field : c.args.subspan(2)) removed += hash->erase(field);
        c.eraseIfEmpty(c.args[1], *hash);
    }
    c.changed = removed > 0;
    reply::integer(c.out, removed);
}

void dump(Command& c, bool fields, bool values) {
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    reply::array(c.out, hash ? hash->size() * (std::size_t{fields} + std::size_t{values}) : 0);
    if (hash == nullptr) return;
    hash->forEach([&](const Hash::Entry& entry) {
        if (fields) reply::bulk(c.out, entry.key);
        if (values) reply::bulk(c.out, entry.value);
    });
}

void hgetall(Command& c) { dump(c, true, true); }
void hkeys(Command& c) { dump(c, true, false); }
void hvals(Command& c) { dump(c, false, true); }

void hlen(Command& c) {
    Hash* hash = nullptr;
    if (c.fetch(c.args[1], hash)) reply::integer(c.out, hash ? static_cast<std::int64_t>(hash->size()) : 0);
}

void hexists(Command& c) {
    Hash* hash = nullptr;
    if (c.fetch(c.args[1], hash)) reply::integer(c.out, hash && hash->find(c.args[2]));
}

void hincrby(Command& c) {
    std::int64_t delta = 0;
    Hash* hash = nullptr;
    if (!c.parse(c.args[3], delta) || !c.fetch(c.args[1], hash)) return;
    std::int64_t number = 0;
    if (auto* entry = hash ? hash->find(c.args[2]) : nullptr) {
        const auto parsed = parseInt(entry->value);
        if (!parsed) return void(c.fail("ERR hash value is not an integer"));
        number = *parsed;
    }
    if (__builtin_add_overflow(number, delta, &number)) {
        c.fail("ERR increment or decrement would overflow");
        return;
    }
    c.fetchOrCreate<Hash>(c.args[1])->findOrInsert(c.args[2]).first->value = std::to_string(number);
    c.changed = true;
    reply::integer(c.out, number);
}

constexpr unsigned kStore = kWrite | kGrows;
constexpr CommandSpec kSpecs[] = {
    {"hset", -4, kStore, hset},     {"hmset", -4, kStore, hmset},   {"hsetnx", 4, kStore, hsetnx},
    {"hget", 3, kRead, hget},       {"hmget", -3, kRead, hmget},    {"hdel", -3, kWrite, hdel},
    {"hgetall", 2, kRead, hgetall}, {"hkeys", 2, kRead, hkeys},     {"hvals", 2, kRead, hvals},
    {"hlen", 2, kRead, hlen},       {"hexists", 3, kRead, hexists}, {"hincrby", 4, kStore, hincrby},
};

}  // namespace

std::span<const CommandSpec> hashCommands() { return kSpecs; }

}  // namespace mr
