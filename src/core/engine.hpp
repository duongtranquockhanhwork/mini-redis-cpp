#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/config.hpp"
#include "core/keyspace.hpp"
#include "core/pubsub.hpp"
#include "core/session.hpp"
#include "net/resp.hpp"

namespace mr {

class Aof;
class Engine;

struct Stats {
    std::int64_t startedAt = 0;  // unix milliseconds
    std::uint64_t connectedClients = 0;
    std::uint64_t totalConnections = 0;
    std::uint64_t totalCommands = 0;
    std::uint64_t keyspaceHits = 0;
    std::uint64_t keyspaceMisses = 0;
    std::uint64_t expiredKeys = 0;
    std::uint64_t evictedKeys = 0;
};

// Everything a command handler may touch while it runs.
struct Command {
    Engine& engine;
    Keyspace& db;
    Session& session;
    Buffer& out;
    Args args;

    // Set by handlers that changed the dataset; only then is it logged.
    bool changed = false;
    // Logged instead of args when replaying args would not give the same
    // result, e.g. relative TTLs.
    std::vector<std::string> logAs;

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

    bool fail(std::string_view message) {
        reply::error(out, message);
        return false;
    }
    bool wrongType() { return fail("WRONGTYPE Operation against a key holding the wrong kind of value"); }
    bool syntaxError() { return fail("ERR syntax error"); }

    // Parse an argument, replying with an error on failure.
    bool parse(std::string_view text, std::int64_t& value);
    bool parse(std::string_view text, double& value);

private:
    void countLookup(bool hit);
};

enum CommandFlags : unsigned {
    kRead = 0,
    kWrite = 1,            // may change the dataset, so it can end up in the AOF
    kGrows = 2,            // may need memory: refused when over maxmemory
    kWhileSubscribed = 4,  // allowed on a connection that is in pub/sub mode
};

struct CommandSpec {
    std::string_view name;  // lower case
    int arity;              // including the name; negative means "at least"
    unsigned flags;
    void (*run)(Command&);
};

// Executes commands against the dataset. Single-threaded by design: one
// command runs to completion before the next starts, so each is atomic.
class Engine {
public:
    explicit Engine(Config config);

    void execute(Session& session, Args args);
    // Runs a command from the AOF: no eviction, no logging, no statistics.
    // Returns an error message, empty on success.
    std::string replay(Args args);

    void attachAof(Aof* aof) { aof_ = aof; }
    Aof* aof() { return aof_; }

    // Tests drive time by hand; the server uses the wall clock.
    void freezeClock(std::int64_t unixMillis);
    void refreshClock();

    // Evicts until memory use is under the limit, for at most half a
    // millisecond: lowering maxmemory on a large dataset takes millions of
    // evictions, which the server spreads over many rounds. Returns false if
    // the policy found nothing to evict.
    bool makeRoom();
    bool overMemoryLimit() const { return config_.maxMemory > 0 && usedMemory() > config_.maxMemory; }

    Keyspace& db() { return db_; }
    Config& config() { return config_; }
    PubSub& pubsub() { return pubsub_; }
    Stats& stats() { return stats_; }
    std::size_t usedMemory() const;
    std::size_t commandCount() const { return commands_.size(); }

    bool shutdownRequested = false;

private:
    // nullptr after writing an error to out.
    const CommandSpec* lookup(Args args, Buffer& out);
    void log(Args args);

    Config config_;
    Keyspace db_;
    PubSub pubsub_;
    Stats stats_;
    Dict<CommandSpec> commands_;
    Aof* aof_ = nullptr;
    Session replaySession_;
    bool clockFrozen_ = false;
};

std::int64_t unixMillis();

}  // namespace mr
