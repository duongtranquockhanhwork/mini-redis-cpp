#include <cmath>

#include "commands/commands.hpp"

namespace mr {
namespace {

void hsetWith(Command& c, bool replyOk) {
    if (c.args.size() % 2 != 0) return void(c.wrongArity());
    Hash* hash = c.fetchOrCreate<Hash>(c.args[1]);
    if (hash == nullptr) return;
    std::int64_t added = 0;
    for (std::size_t i = 2; i < c.args.size(); i += 2) added += hash->set(c.args[i], c.args[i + 1]);
    c.changed(c.args[1]);
    replyOk ? c.reply.ok() : c.reply.integer(added);
}

void hset(Command& c) { hsetWith(c, false); }
void hmset(Command& c) { hsetWith(c, true); }

void hsetnx(Command& c) {
    Hash* hash = c.fetchOrCreate<Hash>(c.args[1]);
    if (hash == nullptr) return;
    const bool missing = !hash->get(c.args[2]);
    if (missing) {
        hash->set(c.args[2], c.args[3]);
        c.changed(c.args[1]);
    }
    c.reply.integer(missing);
}

void replyField(Command& c, Hash* hash, std::string_view field) {
    const auto value = hash ? hash->get(field) : std::nullopt;
    value ? c.reply.bulk(*value) : c.reply.null();
}

void hget(Command& c) {
    Hash* hash = nullptr;
    if (c.fetch(c.args[1], hash)) replyField(c, hash, c.args[2]);
}

void hmget(Command& c) {
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    c.reply.array(c.args.size() - 2);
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
    if (removed > 0) c.changed(c.args[1]);
    c.reply.integer(removed);
}

void hgetall(Command& c) {
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    c.reply.map(hash ? hash->size() : 0);
    if (hash == nullptr) return;
    hash->forEach([&](std::string_view field, std::string_view value) {
        c.reply.bulk(field);
        c.reply.bulk(value);
    });
}

void hkeys(Command& c) {
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    c.reply.array(hash ? hash->size() : 0);
    if (hash) hash->forEach([&](std::string_view field, std::string_view) { c.reply.bulk(field); });
}

void hvals(Command& c) {
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    c.reply.array(hash ? hash->size() : 0);
    if (hash) hash->forEach([&](std::string_view, std::string_view value) { c.reply.bulk(value); });
}

void hlen(Command& c) {
    Hash* hash = nullptr;
    if (c.fetch(c.args[1], hash)) c.reply.integer(hash ? hash->size() : 0);
}

void hexists(Command& c) {
    Hash* hash = nullptr;
    if (c.fetch(c.args[1], hash)) c.reply.integer(hash && hash->get(c.args[2]).has_value());
}

void hstrlen(Command& c) {
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    const auto value = hash ? hash->get(c.args[2]) : std::nullopt;
    c.reply.integer(value ? value->size() : 0);
}

void hincrby(Command& c) {
    std::int64_t delta = 0;
    Hash* hash = nullptr;
    if (!c.parse(c.args[3], delta) || !c.fetch(c.args[1], hash)) return;
    std::int64_t number = 0;
    if (const auto value = hash ? hash->get(c.args[2]) : std::nullopt) {
        const auto parsed = parseInt(*value);
        if (!parsed) return void(c.fail("ERR hash value is not an integer"));
        number = *parsed;
    }
    if (__builtin_add_overflow(number, delta, &number)) {
        return void(c.fail("ERR increment or decrement would overflow"));
    }
    c.fetchOrCreate<Hash>(c.args[1])->set(c.args[2], std::to_string(number));
    c.changed(c.args[1]);
    c.reply.integer(number);
}

void hincrbyfloat(Command& c) {
    const auto delta = parseLongDouble(c.args[3]);
    if (!delta) return void(c.fail("ERR value is not a valid float"));
    if (!std::isfinite(*delta)) return void(c.fail("ERR value is NaN or Infinity"));
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    long double sum = *delta;
    if (const auto value = hash ? hash->get(c.args[2]) : std::nullopt) {
        const auto parsed = parseLongDouble(*value);
        if (!parsed) return void(c.fail("ERR hash value is not a float"));
        sum += *parsed;
    }
    if (!std::isfinite(sum)) return void(c.fail("ERR increment would produce NaN or Infinity"));
    const std::string text = formatLongDouble(sum);
    c.fetchOrCreate<Hash>(c.args[1])->set(c.args[2], text);
    c.changed(c.args[1]);
    // Another machine may round differently.
    c.logAs = {"HSET", std::string(c.args[1]), std::string(c.args[2]), text};
    c.reply.bulk(text);
}

void hrandfield(Command& c) {
    const bool withValues = c.args.size() == 4 && equalsIgnoreCase(c.args[3], "withvalues");
    std::int64_t count = 1;
    if (c.args.size() > 2 && !parseRandomCount(c, c.args[2], count)) return;
    if (c.args.size() > 4 || (c.args.size() == 4 && !withValues)) return void(c.syntaxError());
    Hash* hash = nullptr;
    if (!c.fetch(c.args[1], hash)) return;
    if (c.args.size() == 2) return hash ? c.reply.bulk(hash->random(c.db.random()).first) : c.reply.null();
    if (hash == nullptr) return c.reply.array(0);

    const auto picked = pickRandom(c.db.random(), *hash, count);
    const bool nested = withValues && c.reply.resp3();
    c.reply.array(picked.size() * (withValues && !nested ? 2 : 1));
    for (const auto& [field, value] : picked) {
        if (nested) c.reply.array(2);
        c.reply.bulk(field);
        if (withValues) c.reply.bulk(value);
    }
}

void hscan(Command& c) {
    ScanRequest request;
    Hash* hash = nullptr;
    if (!request.parse(c, 2, false) || !c.fetch(c.args[1], hash)) return;
    std::vector<std::string_view> found;
    std::size_t visited = 0;
    request.run(visited, [&](std::uint64_t cursor) -> std::uint64_t {
        if (hash == nullptr) return 0;
        return hash->scan(cursor, [&](std::string_view field, std::string_view value) {
            ++visited;
            if (globMatch(request.pattern, field)) found.insert(found.end(), {field, value});
        });
    });
    request.reply(c, found);
}

constexpr CommandSpec kSpecs[] = {
    {"hset", -4, kStore, hset, "key field value [field value ...]", "Sets fields of a hash"},
    {"hmset", -4, kStore, hmset, "key field value [field value ...]",
     "Sets fields of a hash (old form of HSET)"},
    {"hsetnx", 4, kStore, hsetnx, "key field value", "Sets a field unless it exists"},
    {"hget", 3, kRead, hget, "key field", "Gets a field of a hash"},
    {"hmget", -3, kRead, hmget, "key field [field ...]", "Gets several fields of a hash"},
    {"hdel", -3, kWrite, hdel, "key field [field ...]", "Deletes fields of a hash"},
    {"hgetall", 2, kRead, hgetall, "key", "All fields and values of a hash"},
    {"hkeys", 2, kRead, hkeys, "key", "All fields of a hash"},
    {"hvals", 2, kRead, hvals, "key", "All values of a hash"},
    {"hlen", 2, kRead, hlen, "key", "The number of fields of a hash"},
    {"hexists", 3, kRead, hexists, "key field", "Whether a hash has a field"},
    {"hstrlen", 3, kRead, hstrlen, "key field", "The length of a field's value"},
    {"hincrby", 4, kStore, hincrby, "key field increment", "Adds to a whole number in a hash"},
    {"hincrbyfloat", 4, kStore, hincrbyfloat, "key field increment", "Adds to a decimal number in a hash"},
    {"hrandfield", -2, kRead, hrandfield, "key [count [WITHVALUES]]", "Random fields of a hash"},
    {"hscan", -3, kRead, hscan, "key cursor [MATCH pattern] [COUNT count]",
     "Walks through a hash in small steps"},
};

}  // namespace

std::span<const CommandSpec> hashCommands() { return kSpecs; }

}  // namespace mr
