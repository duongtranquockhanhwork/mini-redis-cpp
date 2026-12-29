#include "commands/commands.hpp"

namespace mr {

bool toDeadline(Command& c, std::int64_t value, bool seconds, bool relative, std::int64_t& deadline) {
    deadline = value;
    if ((seconds && __builtin_mul_overflow(deadline, 1000, &deadline)) ||
        (relative && __builtin_add_overflow(deadline, c.db.now(), &deadline))) {
        return c.fail("ERR invalid expire time in '" + toLower(c.args[0]) + "' command");
    }
    return true;
}

namespace {

void del(Command& c) {
    std::int64_t removed = 0;
    for (const auto key : c.args.subspan(1)) removed += c.db.erase(key);
    c.changed = removed > 0;
    reply::integer(c.out, removed);
}

void exists(Command& c) {
    std::int64_t found = 0;
    for (const auto key : c.args.subspan(1)) found += c.db.find(key) != nullptr;
    reply::integer(c.out, found);
}

void expireWith(Command& c, bool seconds, bool relative) {
    bool nx = false, xx = false, gt = false, lt = false;
    for (const auto option : c.args.subspan(3)) {
        if (equalsIgnoreCase(option, "nx"))
            nx = true;
        else if (equalsIgnoreCase(option, "xx"))
            xx = true;
        else if (equalsIgnoreCase(option, "gt"))
            gt = true;
        else if (equalsIgnoreCase(option, "lt"))
            lt = true;
        else {
            c.fail("ERR Unsupported option " + std::string(option));
            return;
        }
    }
    if (nx && (xx || gt || lt)) {
        c.fail("ERR NX and XX, GT or LT options at the same time are not compatible");
        return;
    }
    if (gt && lt) {
        c.fail("ERR GT and LT options at the same time are not compatible");
        return;
    }
    std::int64_t value = 0;
    std::int64_t deadline = 0;
    if (!c.parse(c.args[2], value) || !toDeadline(c, value, seconds, relative, deadline)) return;

    Keyspace::Entry* entry = c.db.find(c.args[1]);
    if (entry == nullptr) return reply::integer(c.out, 0);
    const auto current = c.db.deadline(*entry);  // none counts as "never expires"
    if ((nx && current) || (xx && !current) || (gt && (!current || deadline <= *current)) ||
        (lt && current && deadline >= *current)) {
        return reply::integer(c.out, 0);
    }

    c.db.setDeadline(*entry, deadline);
    c.logAs = {"PEXPIREAT", std::string(c.args[1]), std::to_string(deadline)};
    c.changed = true;
    c.db.find(c.args[1]);  // a deadline in the past deletes (and logs DEL) now
    reply::integer(c.out, 1);
}

void expire(Command& c) { expireWith(c, true, true); }
void pexpire(Command& c) { expireWith(c, false, true); }
void expireat(Command& c) { expireWith(c, true, false); }
void pexpireat(Command& c) { expireWith(c, false, false); }

void ttlWith(Command& c, bool seconds) {
    Keyspace::Entry* entry = c.db.find(c.args[1]);
    if (entry == nullptr) return reply::integer(c.out, -2);
    const auto deadline = c.db.deadline(*entry);
    if (!deadline) return reply::integer(c.out, -1);
    const std::int64_t left = *deadline - c.db.now();
    reply::integer(c.out, seconds ? (left + 500) / 1000 : left);
}

void ttl(Command& c) { ttlWith(c, true); }
void pttl(Command& c) { ttlWith(c, false); }

void persist(Command& c) {
    Keyspace::Entry* entry = c.db.find(c.args[1]);
    c.changed = entry && c.db.clearDeadline(*entry);
    reply::integer(c.out, c.changed);
}

void type(Command& c) {
    Keyspace::Entry* entry = c.db.find(c.args[1]);
    reply::simple(c.out, entry ? entry->value.typeName() : "none");
}

void keys(Command& c) {
    std::vector<std::string_view> found;
    c.db.forEachLive([&](const Keyspace::Entry& entry) {
        if (globMatch(c.args[1], entry.key)) found.push_back(entry.key);
    });
    reply::array(c.out, found.size());
    for (const auto key : found) reply::bulk(c.out, key);
}

void scan(Command& c) {
    const std::string cursorText(c.args[1]);
    char* end = nullptr;
    errno = 0;
    std::uint64_t cursor = std::strtoull(cursorText.c_str(), &end, 10);
    if (cursorText.empty() || *end != '\0' || errno != 0 || cursorText[0] == '-') {
        c.fail("ERR invalid cursor");
        return;
    }
    std::string_view pattern = "*";
    std::string typeFilter;
    std::int64_t count = 10;
    for (std::size_t i = 2; i < c.args.size(); i += 2) {
        if (i + 1 >= c.args.size()) return void(c.syntaxError());
        const auto option = c.args[i];
        if (equalsIgnoreCase(option, "match")) {
            pattern = c.args[i + 1];
        } else if (equalsIgnoreCase(option, "type")) {
            typeFilter = toLower(c.args[i + 1]);
        } else if (equalsIgnoreCase(option, "count")) {
            if (!c.parse(c.args[i + 1], count)) return;
            if (count < 1) return void(c.syntaxError());
        } else {
            return void(c.syntaxError());
        }
    }

    std::vector<std::string_view> found;
    std::int64_t visited = 0;
    // Bounded so that a sparse table cannot make one SCAN call run for long.
    std::int64_t bucketBudget = count > INT64_MAX / 10 ? INT64_MAX : count * 10;
    do {
        cursor = c.db.scanLive(cursor, [&](const Keyspace::Entry& entry) {
            ++visited;
            if (!typeFilter.empty() && typeFilter != entry.value.typeName()) return;
            if (globMatch(pattern, entry.key)) found.push_back(entry.key);
        });
    } while (cursor != 0 && visited < count && --bucketBudget > 0);

    reply::array(c.out, 2);
    reply::bulk(c.out, std::to_string(cursor));
    reply::array(c.out, found.size());
    for (const auto key : found) reply::bulk(c.out, key);
}

void rename(Command& c) {
    const auto from = c.args[1];
    const auto to = c.args[2];
    Keyspace::Entry* source = c.db.find(from);
    if (source == nullptr) {
        c.fail("ERR no such key");
        return;
    }
    if (from != to) {
        c.db.erase(to);
        const auto deadline = c.db.deadline(*source);
        c.db.clearDeadline(*source);
        // Entries are stable, so source stays valid across the insert.
        Keyspace::Entry* target = c.db.findOrInsert(to).first;
        target->value = std::move(source->value);
        c.db.erase(from);
        if (deadline) c.db.setDeadline(*target, *deadline);
        c.changed = true;
    }
    reply::ok(c.out);
}

void randomkey(Command& c) {
    Keyspace::Entry* entry = c.db.randomLiveEntry();
    entry ? reply::bulk(c.out, entry->key) : reply::null(c.out);
}

void dbsize(Command& c) { reply::integer(c.out, static_cast<std::int64_t>(c.db.size())); }

void flushall(Command& c) {
    if (c.args.size() > 2 || (c.args.size() == 2 && !equalsIgnoreCase(c.args[1], "sync") &&
                              !equalsIgnoreCase(c.args[1], "async"))) {
        return void(c.syntaxError());
    }
    c.changed = c.db.size() > 0;
    c.db.clear();
    reply::ok(c.out);
}

constexpr CommandSpec kSpecs[] = {
    {"del", -2, kWrite, del},
    {"unlink", -2, kWrite, del},
    {"exists", -2, kRead, exists},
    {"expire", -3, kWrite, expire},
    {"pexpire", -3, kWrite, pexpire},
    {"expireat", -3, kWrite, expireat},
    {"pexpireat", -3, kWrite, pexpireat},
    {"ttl", 2, kRead, ttl},
    {"pttl", 2, kRead, pttl},
    {"persist", 2, kWrite, persist},
    {"type", 2, kRead, type},
    {"keys", 2, kRead, keys},
    {"scan", -2, kRead, scan},
    {"rename", 3, kWrite, rename},
    {"randomkey", 1, kRead, randomkey},
    {"dbsize", 1, kRead, dbsize},
    {"flushall", -1, kWrite, flushall},
    {"flushdb", -1, kWrite, flushall},
};

}  // namespace

std::span<const CommandSpec> keyCommands() { return kSpecs; }

}  // namespace mr
