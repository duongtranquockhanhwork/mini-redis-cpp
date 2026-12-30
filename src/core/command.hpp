#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/keyspace.hpp"
#include "core/session.hpp"
#include "net/resp.hpp"

namespace mr {

class Engine;

enum CommandFlags : unsigned {
    kRead = 0,
    kWrite = 1,            // may change the dataset, so it can end up in the log
    kGrows = 2,            // may need memory: refused when over maxmemory
    kWhileSubscribed = 4,  // allowed on a RESP2 connection in pub/sub mode
    kBeforeAuth = 8,       // allowed without the password
    kNotQueued = 16,       // runs at once even between MULTI and EXEC
    kNotInMulti = 32,      // refused between MULTI and EXEC
    kAdmin = 64,           // may contain secrets: kept out of MONITOR and the slow log
};

struct Command;

struct CommandSpec {
    std::string_view name;  // lower case
    int arity;              // including the name; negative means "at least"
    unsigned flags;
    void (*run)(Command&);
    std::string_view syntax;  // the arguments, for COMMAND DOCS and redis-cli
    std::string_view summary;
};

// One run of a command handler, with everything it may touch.
struct Command {
    Engine& engine;
    Keyspace& db;
    Session& session;
    Args args;
    ReplyWriter reply;
    bool mayWait = false;
    bool retrying = false;  // has waited already, see waitFor

    // Called by a handler for every key it changed. The command is then logged,
    // and clients that watch the key or wait for it get to know.
    void changed(std::string_view key);
    // Logged instead of args when replaying args would not give the same
    // result, e.g. relative TTLs and random choices.
    std::vector<std::string> logAs{};

    // For blocking commands that found nothing: run again when one of the keys
    // has changed. Replies "nothing" if it must not wait or has waited enough.
    void waitFor(Args keys, std::int64_t timeoutMillis);

    // Finds a key of type T. Returns false after replying WRONGTYPE;
    // otherwise value is the object or nullptr if the key is missing.
    template <class T>
    bool fetch(std::string_view key, T*& value) {
        Keyspace::Entry* entry = db.find(key);
        countLookup(entry != nullptr);
        value = entry ? entry->value.template get<T>() : nullptr;
        if (entry && value == nullptr) return wrongType();
        return true;
    }

    // The same for blocking commands. While waiting, a value of another type
    // counts as missing: the right one may still come.
    template <class T>
    bool fetchOrWait(std::string_view key, T*& value) {
        if (!retrying) return fetch(key, value);
        Keyspace::Entry* entry = db.find(key);
        value = entry ? entry->value.template get<T>() : nullptr;
        return true;
    }

    // Finds or creates a key of type T; nullptr after replying WRONGTYPE.
    template <class T>
    T* fetchOrCreate(std::string_view key) {
        auto [entry, created] = db.findOrInsert(key);
        if (created) return &entry->value.template emplace<T>();
        T* value = entry->value.template get<T>();
        if (value == nullptr) wrongType();
        return value;
    }

    // Containers never exist empty: removing the last element removes the key.
    template <class T>
    void eraseIfEmpty(std::string_view key, const T& value) {
        if (value.empty()) db.erase(key);
    }

    // Stores a computed collection: replaces whatever was at key, or removes the
    // key if the result is empty.
    template <class T>
    void storeResult(std::string_view key, T&& value) {
        if (value.empty()) {
            if (db.erase(key)) changed(key);
            return;
        }
        Keyspace::Entry* entry = db.findOrInsert(key).first;
        db.clearDeadline(*entry);
        entry->value.template emplace<std::remove_cvref_t<T>>() = std::forward<T>(value);
        changed(key);
    }

    bool fail(std::string_view message) {
        reply.error(message);
        return false;
    }
    bool wrongType() { return fail("WRONGTYPE Operation against a key holding the wrong kind of value"); }
    bool syntaxError() { return fail("ERR syntax error"); }
    bool wrongArity();

    // Parse an argument, replying with an error on failure.
    bool parse(std::string_view text, std::int64_t& value);
    bool parse(std::string_view text, double& value);
    bool parsePositive(std::string_view text, std::int64_t& value);  // zero is fine too

    // Set by the functions above, read by Engine.
    bool modified = false;
    std::optional<BlockedCommand> wait{};  // with keys and deadline filled in

private:
    void countLookup(bool hit);
};

}  // namespace mr
