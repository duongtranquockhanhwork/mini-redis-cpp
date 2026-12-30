#include "commands/commands.hpp"

namespace mr {
namespace {

void del(Command& c) {
    std::int64_t removed = 0;
    for (const auto key : c.args.subspan(1)) {
        if (!c.db.erase(key)) continue;
        c.changed(key);
        ++removed;
    }
    c.reply.integer(removed);
}

void exists(Command& c) {
    std::int64_t found = 0;
    for (const auto key : c.args.subspan(1)) found += c.db.peek(key) != nullptr;
    c.reply.integer(found);
}

void touch(Command& c) {
    std::int64_t found = 0;
    for (const auto key : c.args.subspan(1)) found += c.db.find(key) != nullptr;
    c.reply.integer(found);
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
    if (entry == nullptr) return c.reply.integer(0);
    const auto current = c.db.deadline(*entry);  // none counts as "never expires"
    if ((nx && current) || (xx && !current) || (gt && (!current || deadline <= *current)) ||
        (lt && current && deadline >= *current)) {
        return c.reply.integer(0);
    }
    applyDeadline(c, c.args[1], *entry, deadline);
    c.reply.integer(1);
}

void expire(Command& c) { expireWith(c, true, true); }
void pexpire(Command& c) { expireWith(c, false, true); }
void expireat(Command& c) { expireWith(c, true, false); }
void pexpireat(Command& c) { expireWith(c, false, false); }

// Replies with the deadline, or -1 if there is none and -2 if there is no key.
void deadlineWith(Command& c, bool seconds, bool relative) {
    Keyspace::Entry* entry = c.db.peek(c.args[1]);
    if (entry == nullptr) return c.reply.integer(-2);
    auto deadline = c.db.deadline(*entry);
    if (!deadline) return c.reply.integer(-1);
    if (relative) *deadline -= c.db.now();
    c.reply.integer(seconds ? (*deadline + 500) / 1000 : *deadline);
}

void ttl(Command& c) { deadlineWith(c, true, true); }
void pttl(Command& c) { deadlineWith(c, false, true); }
void expiretime(Command& c) { deadlineWith(c, true, false); }
void pexpiretime(Command& c) { deadlineWith(c, false, false); }

void persist(Command& c) {
    Keyspace::Entry* entry = c.db.find(c.args[1]);
    const bool had = entry && c.db.clearDeadline(*entry);
    if (had) c.changed(c.args[1]);
    c.reply.integer(had);
}

void type(Command& c) {
    Keyspace::Entry* entry = c.db.peek(c.args[1]);
    c.reply.simple(entry ? entry->value.typeName() : "none");
}

void keys(Command& c) {
    std::vector<std::string_view> found;
    c.db.forEachLive([&](const Keyspace::Entry& entry) {
        if (globMatch(c.args[1], entry.key)) found.push_back(entry.key);
    });
    c.reply.array(found.size());
    for (const auto key : found) c.reply.bulk(key);
}

void scan(Command& c) {
    ScanRequest request;
    if (!request.parse(c, 1, true)) return;
    std::vector<std::string_view> found;
    std::size_t visited = 0;
    request.run(visited, [&](std::uint64_t cursor) {
        return c.db.scanLive(cursor, [&](const Keyspace::Entry& entry) {
            ++visited;
            if (!request.type.empty() && request.type != entry.value.typeName()) return;
            if (globMatch(request.pattern, entry.key)) found.push_back(entry.key);
        });
    });
    request.reply(c, found);
}

void renameWith(Command& c, bool onlyIfFree) {
    const auto from = c.args[1];
    const auto to = c.args[2];
    Keyspace::Entry* source = c.db.find(from);
    if (source == nullptr) {
        c.fail("ERR no such key");
        return;
    }
    const bool blocked = onlyIfFree && c.db.find(to) != nullptr;
    if (from != to && !blocked) {
        c.db.erase(to);
        const auto deadline = c.db.deadline(*source);
        c.db.clearDeadline(*source);
        // Entries are stable, so source stays valid across the insert.
        Keyspace::Entry* target = c.db.findOrInsert(to).first;
        target->value = std::move(source->value);
        c.db.erase(from);
        if (deadline) c.db.setDeadline(*target, *deadline);
        c.changed(from);
        c.changed(to);
    }
    onlyIfFree ? c.reply.integer(!blocked) : c.reply.ok();
}

void rename(Command& c) { renameWith(c, false); }
void renamenx(Command& c) { renameWith(c, true); }

void copy(Command& c) {
    bool replace = false;
    for (std::size_t i = 3; i < c.args.size(); ++i) {
        std::int64_t database = 0;
        if (equalsIgnoreCase(c.args[i], "replace")) {
            replace = true;
        } else if (equalsIgnoreCase(c.args[i], "db") && i + 1 < c.args.size()) {
            if (!c.parse(c.args[++i], database)) return;
            if (database != 0) return void(c.fail("ERR DB index is out of range"));
        } else {
            return void(c.syntaxError());
        }
    }
    const auto from = c.args[1];
    const auto to = c.args[2];
    if (from == to) return void(c.fail("ERR source and destination objects are the same"));
    Keyspace::Entry* source = c.db.find(from);
    if (source == nullptr || (!replace && c.db.find(to))) return c.reply.integer(0);
    Keyspace::Entry* target = c.db.findOrInsert(to).first;
    copyValue(source->value, target->value);
    c.db.clearDeadline(*target);
    if (const auto deadline = c.db.deadline(*source)) c.db.setDeadline(*target, *deadline);
    c.changed(to);
    c.reply.integer(1);
}

void randomkey(Command& c) {
    Keyspace::Entry* entry = c.db.randomLiveEntry();
    entry ? c.reply.bulk(entry->key) : c.reply.null();
}

void dbsize(Command& c) { c.reply.integer(c.db.size()); }

void flushall(Command& c) {
    if (c.args.size() > 2 || (c.args.size() == 2 && !equalsIgnoreCase(c.args[1], "sync") &&
                              !equalsIgnoreCase(c.args[1], "async"))) {
        return void(c.syntaxError());
    }
    c.modified = c.db.size() > 0;
    c.engine.allKeysWillGo();
    c.db.clear();
    c.reply.ok();
}

const char* encodingOf(const Object& object) {
    if (object.get<std::string>()) return "raw";
    if (object.get<List>()) return "ringbuffer";
    if (const auto* hash = object.get<Hash>()) return hash->table() ? "hashtable" : "packed";
    if (const auto* set = object.get<Set>()) return set->table() ? "hashtable" : "packed";
    return object.get<ZSet>()->isPacked() ? "packed" : "skiplist";
}

void object(Command& c) {
    const auto action = c.args[1];
    if (c.args.size() != 3) {
        c.fail("ERR OBJECT supports ENCODING <key>, IDLETIME <key> and REFCOUNT <key>");
        return;
    }
    Keyspace::Entry* entry = c.db.peek(c.args[2]);
    if (entry == nullptr) return c.reply.null();
    if (equalsIgnoreCase(action, "encoding")) {
        c.reply.bulk(encodingOf(entry->value));
    } else if (equalsIgnoreCase(action, "idletime")) {
        c.reply.integer((static_cast<std::uint32_t>(c.db.now()) - entry->value.lastUsed) / 1000);
    } else if (equalsIgnoreCase(action, "refcount")) {
        c.reply.integer(1);
    } else {
        c.fail("ERR unknown subcommand '" + std::string(action.substr(0, 128)) + "'. Try OBJECT ENCODING.");
    }
}

constexpr CommandSpec kSpecs[] = {
    {"del", -2, kWrite, del, "key [key ...]", "Deletes keys"},
    {"unlink", -2, kWrite, del, "key [key ...]", "Deletes keys (the same as DEL)"},
    {"exists", -2, kRead, exists, "key [key ...]", "Counts how many of the keys exist"},
    {"touch", -2, kRead, touch, "key [key ...]", "Marks keys as just used"},
    {"expire", -3, kWrite, expire, "key seconds [NX|XX|GT|LT]", "Deletes a key after some seconds"},
    {"pexpire", -3, kWrite, pexpire, "key milliseconds [NX|XX|GT|LT]",
     "Deletes a key after some milliseconds"},
    {"expireat", -3, kWrite, expireat, "key unix-time-seconds [NX|XX|GT|LT]",
     "Deletes a key at a given time"},
    {"pexpireat", -3, kWrite, pexpireat, "key unix-time-milliseconds [NX|XX|GT|LT]",
     "Deletes a key at a given time in milliseconds"},
    {"ttl", 2, kRead, ttl, "key", "Seconds until a key expires"},
    {"pttl", 2, kRead, pttl, "key", "Milliseconds until a key expires"},
    {"expiretime", 2, kRead, expiretime, "key", "When a key expires, in unix seconds"},
    {"pexpiretime", 2, kRead, pexpiretime, "key", "When a key expires, in unix milliseconds"},
    {"persist", 2, kWrite, persist, "key", "Removes the expiry of a key"},
    {"type", 2, kRead, type, "key", "The type of the value at a key"},
    {"keys", 2, kRead, keys, "pattern",
     "All keys that match a pattern; blocks the server on a large database"},
    {"scan", -2, kRead, scan, "cursor [MATCH pattern] [COUNT count] [TYPE type]",
     "Walks through all keys in small steps"},
    {"rename", 3, kWrite, rename, "key newkey", "Renames a key, overwriting the new name"},
    {"renamenx", 3, kWrite, renamenx, "key newkey", "Renames a key unless the new name is taken"},
    {"copy", -3, kStore, copy, "source destination [DB destination-db] [REPLACE]",
     "Copies a value to another key"},
    {"randomkey", 1, kRead, randomkey, "", "A random key"},
    {"dbsize", 1, kRead, dbsize, "", "The number of keys"},
    {"flushall", -1, kWrite, flushall, "[ASYNC|SYNC]", "Deletes everything"},
    {"flushdb", -1, kWrite, flushall, "[ASYNC|SYNC]", "Deletes everything"},
    {"object", -2, kRead, object, "<ENCODING key|IDLETIME key|REFCOUNT key>", "How a value is stored"},
};

}  // namespace

std::span<const CommandSpec> keyCommands() { return kSpecs; }

}  // namespace mr
