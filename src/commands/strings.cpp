#include "commands/commands.hpp"

namespace mr {
namespace {

// Stores a string, dropping any previous type and TTL.
Keyspace::Entry& store(Command& c, std::string_view key, std::string_view value) {
    Keyspace::Entry* entry = c.db.findOrInsert(key).first;
    c.db.clearDeadline(*entry);
    entry->value.emplace<std::string>() = value;
    c.changed = true;
    return *entry;
}

void replyValue(Command& c, const std::string* value) {
    value ? reply::bulk(c.out, *value) : reply::null(c.out);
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

bool parsePositiveTtl(Command& c, std::string_view text, bool seconds, bool relative,
                      std::optional<std::int64_t>& out) {
    std::int64_t value = 0;
    std::int64_t deadline = 0;
    if (!c.parse(text, value)) return false;
    if (value <= 0) return c.fail("ERR invalid expire time in '" + toLower(c.args[0]) + "' command");
    if (!toDeadline(c, value, seconds, relative, deadline)) return false;
    out = deadline;
    return true;
}

bool parseSetOptions(Command& c, SetOptions& options) {
    for (std::size_t i = 3; i < c.args.size(); ++i) {
        const std::string option = toLower(c.args[i].substr(0, 16));
        if (option == "nx")
            options.onlyIfMissing = true;
        else if (option == "xx")
            options.onlyIfExists = true;
        else if (option == "keepttl")
            options.keepTtl = true;
        else if (option == "get")
            options.returnOld = true;
        else if (option == "ex" || option == "px" || option == "exat" || option == "pxat") {
            if (i + 1 >= c.args.size() || options.deadline) return c.syntaxError();
            const bool seconds = option[0] == 'e';
            const bool relative = option.size() == 2;
            if (!parsePositiveTtl(c, c.args[++i], seconds, relative, options.deadline)) return false;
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
        if (!options.returnOld) reply::null(c.out);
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
    if (!options.returnOld) reply::ok(c.out);
}

void setexWith(Command& c, bool seconds) {
    std::optional<std::int64_t> deadline;
    if (!parsePositiveTtl(c, c.args[2], seconds, true, deadline)) return;
    c.db.setDeadline(store(c, c.args[1], c.args[3]), *deadline);
    c.logAs = {"SET", std::string(c.args[1]), std::string(c.args[3]), "PXAT", std::to_string(*deadline)};
    reply::ok(c.out);
}
void setex(Command& c) { setexWith(c, true); }
void psetex(Command& c) { setexWith(c, false); }

void setnx(Command& c) {
    const bool missing = c.db.find(c.args[1]) == nullptr;
    if (missing) store(c, c.args[1], c.args[2]);
    reply::integer(c.out, missing);
}

void getset(Command& c) {
    std::string* old = nullptr;
    if (!c.fetch(c.args[1], old)) return;
    replyValue(c, old);
    store(c, c.args[1], c.args[2]);
}

void getdel(Command& c) {
    std::string* old = nullptr;
    if (!c.fetch(c.args[1], old)) return;
    replyValue(c, old);
    c.changed = old && c.db.erase(c.args[1]);
    if (c.changed) c.logAs = {"DEL", std::string(c.args[1])};
}

void mget(Command& c) {
    reply::array(c.out, c.args.size() - 1);
    for (const auto key : c.args.subspan(1)) {
        Keyspace::Entry* entry = c.db.find(key);
        // By definition MGET treats other types as missing instead of failing.
        replyValue(c, entry ? entry->value.get<std::string>() : nullptr);
    }
}

void mset(Command& c) {
    if (c.args.size() % 2 == 0) {
        c.fail("ERR wrong number of arguments for 'mset' command");
        return;
    }
    for (std::size_t i = 1; i < c.args.size(); i += 2) store(c, c.args[i], c.args[i + 1]);
    reply::ok(c.out);
}

void append(Command& c) {
    std::string* value = nullptr;
    if (!c.fetch(c.args[1], value)) return;
    if (value && value->size() + c.args[2].size() > static_cast<std::size_t>(RespParser::kMaxBulk)) {
        c.fail("ERR string exceeds maximum allowed size (512MB)");
        return;
    }
    value = c.fetchOrCreate<std::string>(c.args[1]);
    value->append(c.args[2]);
    c.changed = true;
    reply::integer(c.out, static_cast<std::int64_t>(value->size()));
}

void strlen(Command& c) {
    std::string* value = nullptr;
    if (c.fetch(c.args[1], value)) {
        reply::integer(c.out, value ? static_cast<std::int64_t>(value->size()) : 0);
    }
}

void getrange(Command& c) {
    std::int64_t start = 0;
    std::int64_t stop = 0;
    std::string* value = nullptr;
    if (!c.parse(c.args[2], start) || !c.parse(c.args[3], stop) || !c.fetch(c.args[1], value)) return;
    if (value == nullptr) return reply::bulk(c.out, "");
    // Unlike list ranges, a negative stop before the start clamps to 0.
    if (!(start < 0 && stop < 0 && start > stop)) {
        stop = stop < 0 ? std::max<std::int64_t>(stop + static_cast<std::int64_t>(value->size()), 0) : stop;
        const IndexRange range = resolveRange(start, stop, value->size());
        return reply::bulk(c.out, std::string_view(*value).substr(range.first, range.count()));
    }
    reply::bulk(c.out, "");
}

void add(Command& c, std::int64_t delta) {
    std::string* value = nullptr;
    if (!c.fetch(c.args[1], value)) return;
    std::int64_t number = 0;
    if (value && !c.parse(*value, number)) return;
    if (__builtin_add_overflow(number, delta, &number)) {
        c.fail("ERR increment or decrement would overflow");
        return;
    }
    // Written in place so that an existing TTL survives.
    *c.fetchOrCreate<std::string>(c.args[1]) = std::to_string(number);
    c.changed = true;
    reply::integer(c.out, number);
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
    if (delta == INT64_MIN) {
        c.fail("ERR decrement would overflow");
        return;
    }
    add(c, -delta);
}

constexpr unsigned kStore = kWrite | kGrows;
constexpr CommandSpec kSpecs[] = {
    {"get", 2, kRead, get},        {"set", -3, kStore, set},     {"setex", 4, kStore, setex},
    {"psetex", 4, kStore, psetex}, {"setnx", 3, kStore, setnx},  {"getset", 3, kStore, getset},
    {"getdel", 2, kWrite, getdel}, {"mget", -2, kRead, mget},    {"mset", -3, kStore, mset},
    {"append", 3, kStore, append}, {"strlen", 2, kRead, strlen}, {"getrange", 4, kRead, getrange},
    {"incr", 2, kStore, incr},     {"decr", 2, kStore, decr},    {"incrby", 3, kStore, incrby},
    {"decrby", 3, kStore, decrby},
};

}  // namespace

std::span<const CommandSpec> stringCommands() { return kSpecs; }

}  // namespace mr
