#include <cmath>

#include "commands/commands.hpp"

namespace mr {
namespace {

// Stores a string, dropping any previous type and TTL.
Keyspace::Entry& store(Command& c, std::string_view key, std::string_view value) {
    Keyspace::Entry* entry = c.db.findOrInsert(key).first;
    c.db.clearDeadline(*entry);
    entry->value.emplace<std::string>() = value;
    c.changed(key);
    return *entry;
}

void replyValue(Command& c, const std::string* value) { value ? c.reply.bulk(*value) : c.reply.null(); }

bool fits(Command& c, std::size_t size) {
    return size <= static_cast<std::size_t>(RespParser::kMaxBulk) ||
           c.fail("ERR string exceeds maximum allowed size (proto-max-bulk-len)");
}

void get(Command& c) {
    std::string* value = nullptr;
    if (c.fetch(c.args[1], value)) replyValue(c, value);
}

struct SetOptions {
    bool onlyIfMissing = false;
    bool onlyIfExists = false;
    bool keepTtl = false;
    bool returnOld = false;
    std::optional<std::int64_t> deadline;
};

bool parseSetOptions(Command& c, SetOptions& options) {
    for (std::size_t i = 3; i < c.args.size(); ++i) {
        const std::string option = toLower(c.args[i].substr(0, 16));
        if (option == "nx") {
            options.onlyIfMissing = true;
        } else if (option == "xx") {
            options.onlyIfExists = true;
        } else if (option == "keepttl") {
            options.keepTtl = true;
        } else if (option == "get") {
            options.returnOld = true;
        } else if (isTtlOption(option)) {
            if (i + 1 >= c.args.size() || options.deadline) return c.syntaxError();
            if (!parseTtlOption(c, option, c.args[++i], options.deadline)) return false;
        } else {
            return c.syntaxError();
        }
    }
    if ((options.onlyIfMissing && options.onlyIfExists) || (options.keepTtl && options.deadline)) {
        return c.syntaxError();
    }
    return true;
}

void set(Command& c) {
    SetOptions options;
    if (!parseSetOptions(c, options)) return;
    const auto key = c.args[1];

    Keyspace::Entry* existing = c.db.find(key);
    if (options.returnOld) {
        const std::string* old = existing ? existing->value.get<std::string>() : nullptr;
        if (existing && !old) return void(c.wrongType());
        replyValue(c, old);
    }
    if ((options.onlyIfMissing && existing) || (options.onlyIfExists && !existing)) {
        if (!options.returnOld) c.reply.null();
        return;
    }

    auto deadline = options.deadline;
    if (options.keepTtl && existing) deadline = c.db.deadline(*existing);
    Keyspace::Entry& entry = store(c, key, c.args[2]);
    if (deadline) c.db.setDeadline(entry, *deadline);

    // Log the outcome, not the request: conditions already held and a relative
    // TTL would restart from zero on every replay.
    if (c.args.size() > 3) {
        c.logAs = {"SET", std::string(key), std::string(c.args[2])};
        if (deadline) {
            c.logAs.emplace_back("PXAT");
            c.logAs.push_back(std::to_string(*deadline));
        }
    }
    if (!options.returnOld) c.reply.ok();
}

void setexWith(Command& c, std::string_view unit) {
    std::optional<std::int64_t> deadline;
    if (!parseTtlOption(c, unit, c.args[2], deadline)) return;
    c.db.setDeadline(store(c, c.args[1], c.args[3]), *deadline);
    c.logAs = {"SET", std::string(c.args[1]), std::string(c.args[3]), "PXAT", std::to_string(*deadline)};
    c.reply.ok();
}
void setex(Command& c) { setexWith(c, "ex"); }
void psetex(Command& c) { setexWith(c, "px"); }

void setnx(Command& c) {
    const bool missing = c.db.find(c.args[1]) == nullptr;
    if (missing) store(c, c.args[1], c.args[2]);
    c.reply.integer(missing);
}

void getset(Command& c) {
    std::string* old = nullptr;
    if (!c.fetch(c.args[1], old)) return;
    replyValue(c, old);
    store(c, c.args[1], c.args[2]);
    c.logAs = {"SET", std::string(c.args[1]), std::string(c.args[2])};
}

void getdel(Command& c) {
    std::string* old = nullptr;
    if (!c.fetch(c.args[1], old)) return;
    replyValue(c, old);
    if (old == nullptr) return;
    c.db.erase(c.args[1]);
    c.changed(c.args[1]);
    c.logAs = {"DEL", std::string(c.args[1])};
}

void getex(Command& c) {
    const std::string option = c.args.size() > 2 ? toLower(c.args[2].substr(0, 16)) : "";
    const bool persist = c.args.size() == 3 && option == "persist";
    const bool expire = c.args.size() == 4 && isTtlOption(option);
    if (c.args.size() > 2 && !persist && !expire) return void(c.syntaxError());

    std::string* value = nullptr;
    if (!c.fetch(c.args[1], value)) return;
    if (value == nullptr) return c.reply.null();
    std::optional<std::int64_t> deadline;
    if (expire && !parseTtlOption(c, option, c.args[3], deadline)) return;
    c.reply.bulk(*value);
    Keyspace::Entry& entry = *c.db.find(c.args[1]);
    if (expire) {
        applyDeadline(c, c.args[1], entry, *deadline);
    } else if (persist && c.db.clearDeadline(entry)) {
        c.changed(c.args[1]);
        c.logAs = {"PERSIST", std::string(c.args[1])};
    }
}

void mget(Command& c) {
    c.reply.array(c.args.size() - 1);
    for (const auto key : c.args.subspan(1)) {
        Keyspace::Entry* entry = c.db.find(key);
        // By definition MGET treats other types as missing instead of failing.
        replyValue(c, entry ? entry->value.get<std::string>() : nullptr);
    }
}

bool storePairs(Command& c, bool onlyIfAllMissing) {
    if (c.args.size() % 2 == 0) return c.wrongArity();
    for (std::size_t i = 1; onlyIfAllMissing && i < c.args.size(); i += 2) {
        if (c.db.find(c.args[i])) {
            c.reply.integer(0);
            return false;
        }
    }
    for (std::size_t i = 1; i < c.args.size(); i += 2) store(c, c.args[i], c.args[i + 1]);
    return true;
}

void mset(Command& c) {
    if (storePairs(c, false)) c.reply.ok();
}
void msetnx(Command& c) {
    if (storePairs(c, true)) c.reply.integer(1);
}

void append(Command& c) {
    std::string* value = nullptr;
    if (!c.fetch(c.args[1], value) || !fits(c, (value ? value->size() : 0) + c.args[2].size())) return;
    if (value == nullptr) value = c.fetchOrCreate<std::string>(c.args[1]);
    value->append(c.args[2]);
    c.changed(c.args[1]);
    c.reply.integer(value->size());
}

void strlen(Command& c) {
    std::string* value = nullptr;
    if (c.fetch(c.args[1], value)) c.reply.integer(value ? value->size() : 0);
}

void getrange(Command& c) {
    std::int64_t start = 0;
    std::int64_t stop = 0;
    std::string* value = nullptr;
    if (!c.parse(c.args[2], start) || !c.parse(c.args[3], stop) || !c.fetch(c.args[1], value)) return;
    if (value == nullptr || (start < 0 && stop < 0 && start > stop)) return c.reply.bulk("");
    // Unlike in list ranges, a stop before the start of the string means 0.
    if (stop < 0) stop = std::max<std::int64_t>(stop + static_cast<std::int64_t>(value->size()), 0);
    const IndexRange range = resolveRange(start, stop, value->size());
    c.reply.bulk(std::string_view(*value).substr(range.first, range.count()));
}

void setrange(Command& c) {
    std::int64_t offset = 0;
    if (!c.parse(c.args[2], offset)) return;
    if (offset < 0) return void(c.fail("ERR offset is out of range"));
    std::string* value = nullptr;
    if (!c.fetch(c.args[1], value)) return;
    const auto patch = c.args[3];
    if (patch.empty()) return c.reply.integer(value ? value->size() : 0);
    const auto at = static_cast<std::size_t>(offset);
    if (!fits(c, std::max(at, patch.size())) || !fits(c, at + patch.size())) return;
    if (value == nullptr) value = c.fetchOrCreate<std::string>(c.args[1]);
    if (value->size() < at + patch.size()) value->resize(at + patch.size());  // pads with zero bytes
    value->replace(at, patch.size(), patch);
    c.changed(c.args[1]);
    c.reply.integer(value->size());
}

void add(Command& c, std::int64_t delta) {
    std::string* value = nullptr;
    if (!c.fetch(c.args[1], value)) return;
    std::int64_t number = 0;
    if (value && !c.parse(*value, number)) return;
    if (__builtin_add_overflow(number, delta, &number)) {
        return void(c.fail("ERR increment or decrement would overflow"));
    }
    // Written in place so that an existing TTL survives.
    if (value == nullptr) value = c.fetchOrCreate<std::string>(c.args[1]);
    *value = std::to_string(number);
    c.changed(c.args[1]);
    c.reply.integer(number);
}

void incr(Command& c) { add(c, 1); }
void decr(Command& c) { add(c, -1); }
void incrby(Command& c) {
    std::int64_t delta = 0;
    if (c.parse(c.args[2], delta)) add(c, delta);
}
void decrby(Command& c) {
    std::int64_t delta = 0;
    if (!c.parse(c.args[2], delta)) return;
    if (delta == INT64_MIN) return void(c.fail("ERR decrement would overflow"));
    add(c, -delta);
}

void incrbyfloat(Command& c) {
    std::string* value = nullptr;
    if (!c.fetch(c.args[1], value)) return;
    const auto current = value ? parseLongDouble(*value) : std::optional(0.0L);
    const auto delta = parseLongDouble(c.args[2]);
    if (!current || !delta) return void(c.fail("ERR value is not a valid float"));
    const long double sum = *current + *delta;
    if (!std::isfinite(sum)) return void(c.fail("ERR increment would produce NaN or Infinity"));
    if (value == nullptr) value = c.fetchOrCreate<std::string>(c.args[1]);
    *value = formatLongDouble(sum);
    c.changed(c.args[1]);
    // Another machine may round differently.
    c.logAs = {"SET", std::string(c.args[1]), *value, "KEEPTTL"};
    c.reply.bulk(*value);
}

constexpr CommandSpec kSpecs[] = {
    {"get", 2, kRead, get, "key", "Gets the string at a key"},
    {"set", -3, kStore, set,
     "key value [NX|XX] [GET] "
     "[EX seconds|PX milliseconds|EXAT unix-time-seconds|PXAT unix-time-milliseconds|KEEPTTL]",
     "Sets the string at a key"},
    {"setex", 4, kStore, setex, "key seconds value", "Sets a string that expires after some seconds"},
    {"psetex", 4, kStore, psetex, "key milliseconds value",
     "Sets a string that expires after some milliseconds"},
    {"setnx", 3, kStore, setnx, "key value", "Sets a string unless the key exists"},
    {"getset", 3, kStore, getset, "key value", "Sets a string and returns the old one"},
    {"getdel", 2, kWrite, getdel, "key", "Gets a string and deletes the key"},
    {"getex", -2, kWrite, getex,
     "key [EX seconds|PX milliseconds|EXAT unix-time-seconds|PXAT unix-time-milliseconds|PERSIST]",
     "Gets a string and changes its expiry"},
    {"mget", -2, kRead, mget, "key [key ...]", "Gets several strings"},
    {"mset", -3, kStore, mset, "key value [key value ...]", "Sets several strings"},
    {"msetnx", -3, kStore, msetnx, "key value [key value ...]",
     "Sets several strings unless one of the keys exists"},
    {"append", 3, kStore, append, "key value", "Adds text to the end of a string"},
    {"strlen", 2, kRead, strlen, "key", "The length of a string"},
    {"getrange", 4, kRead, getrange, "key start end", "A part of a string"},
    {"substr", 4, kRead, getrange, "key start end", "A part of a string (old name of GETRANGE)"},
    {"setrange", 4, kStore, setrange, "key offset value", "Overwrites a part of a string"},
    {"incr", 2, kStore, incr, "key", "Adds 1 to a number"},
    {"decr", 2, kStore, decr, "key", "Subtracts 1 from a number"},
    {"incrby", 3, kStore, incrby, "key increment", "Adds to a whole number"},
    {"decrby", 3, kStore, decrby, "key decrement", "Subtracts from a whole number"},
    {"incrbyfloat", 3, kStore, incrbyfloat, "key increment", "Adds to a decimal number"},
};

}  // namespace

std::span<const CommandSpec> stringCommands() { return kSpecs; }

}  // namespace mr
