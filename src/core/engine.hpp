#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/command.hpp"
#include "core/config.hpp"
#include "core/keyspace.hpp"
#include "core/pubsub.hpp"
#include "core/session.hpp"
#include "core/session_index.hpp"
#include "core/slow_log.hpp"
#include "core/waiting_room.hpp"

namespace mr {

class Aof;
class Replication;

// Commands per second without a timer: counts per second of the clock and
// reports the last complete one.
class Rate {
public:
    void count(std::int64_t second) {
        roll(second);
        ++current_;
    }
    std::uint64_t lastSecond(std::int64_t second) {
        roll(second);
        return previous_;
    }

private:
    void roll(std::int64_t second) {
        if (second == second_) return;
        previous_ = second == second_ + 1 ? current_ : 0;
        current_ = 0;
        second_ = second;
    }
    std::int64_t second_ = 0;
    std::uint64_t current_ = 0;
    std::uint64_t previous_ = 0;
};

struct Stats {
    std::int64_t startedAt = 0;  // unix milliseconds
    std::uint64_t totalConnections = 0;
    std::uint64_t totalCommands = 0;
    Rate commandRate{};
    std::uint64_t bytesReceived = 0;
    std::uint64_t bytesSent = 0;
    std::uint64_t keyspaceHits = 0;
    std::uint64_t keyspaceMisses = 0;
    std::uint64_t expiredKeys = 0;
    std::uint64_t evictedKeys = 0;
};

// Executes commands against the dataset. Single-threaded by design: one
// command runs to completion before the next starts, so each is atomic.
class Engine {
public:
    struct Registered {
        CommandSpec spec;
        std::string_view group;
        std::uint64_t calls = 0;
        std::uint64_t micros = 0;
    };

    explicit Engine(Config config);

    // Every client has to be announced before its first command and when it
    // leaves.
    void open(Session& session);
    void close(Session& session);
    void execute(Session& session, Args args);

    // Applies one command from the AOF. Returns an error message, empty on
    // success. See LogReader.
    std::string replay(Session& session, Args args);
    void attachAof(Aof* aof) { aof_ = aof; }
    Aof* aof() { return aof_; }
    void attachReplication(Replication* replication) { replication_ = replication; }
    Replication* replication() { return replication_; }
    // Passes a command on to the replicas, but not to the AOF.
    void forward(Args args);

    // Commands need two clocks: the date for deadlines, and one that never
    // jumps for measuring. Both are read once per event loop round; in between
    // refreshClock() reads only the second and derives the first.
    void syncClock();
    void refreshClock();
    void freezeClock(std::int64_t unixMillis);  // tests drive time by hand
    std::int64_t unixMicros() const { return steadyMicros_ + wallOffset_; }

    // Work that is done in small portions between commands: expiry, resizing,
    // eviction, and blocked clients that have waited long enough.
    void housekeeping();
    // How long the event loop may sleep until there is more of it: 0 for not at
    // all, nothing for as long as it likes.
    std::optional<std::int64_t> idleMillis() const;

    // Evicts until memory use is under the limit, for at most half a
    // millisecond: lowering maxmemory on a large dataset takes millions of
    // evictions. Returns false if the policy found nothing to evict.
    bool makeRoom();
    bool overMemoryLimit() const;
    std::size_t usedMemory() const;

    // Transactions and blocking commands
    void runTransaction(Session& session, const Transaction& transaction);
    void keyChanged(std::string_view key);
    void allKeysWillGo();  // before clearing the database
    void watch(Session& session, std::string_view key);
    void unwatchAll(Session& session);
    bool watchedKeyChanged(Session& session);
    // Ends the waiting of a blocked client. An empty error means "timed out".
    void unblock(Session& session, std::string_view error);
    void unblockAll(std::string_view error);
    // The connection is gone, so nothing may be taken out of a list for it.
    void stopWaiting(Session& session) { waiting_.leave(session); }
    std::size_t blockedClients() const { return waiting_.size(); }

    void setMonitoring(Session& session, bool on);

    Keyspace& db() { return db_; }
    Config& config() { return config_; }
    PubSub& pubsub() { return pubsub_; }
    Stats& stats() { return stats_; }
    std::uint64_t commandsPerSecond() { return stats_.commandRate.lastSecond(db_.now() / 1000); }
    void resetStats();
    SlowLog& slowLog() { return slowLog_; }
    const std::map<std::uint64_t, Session*>& sessions() const { return sessions_; }
    std::size_t clientCount() const;  // without replicas
    Dict<Registered>& commands() { return commands_; }

    bool shutdownRequested = false;

private:
    // nullptr after setting error.
    Registered* lookup(Args args, std::string& error);
    // Why this client may not run this command now; empty if it may.
    std::string refusal(const Session& session, const Registered& command);
    void run(Session& session, Registered& command, Args args);
    // Returns false if the command has to wait (again).
    bool retry(Session& session, bool mayWait);
    void serveWaiting();

    bool isRecording() const;
    // The log is a list of changes ("effects") rather than requests. They are
    // collected while a command or a transaction runs and handed on at the end.
    void log(Args args);
    void commitLog(bool asTransaction);

    void showToMonitors(const Session& session, Args args);

    Config config_;
    Keyspace db_;
    PubSub pubsub_;
    Stats stats_;
    SlowLog slowLog_;
    Dict<Registered> commands_;
    std::map<std::uint64_t, Session*> sessions_;  // by id
    std::vector<Session*> monitors_;
    SessionIndex watchers_;
    WaitingRoom waiting_;

    Aof* aof_ = nullptr;
    Replication* replication_ = nullptr;
    Buffer effects_;
    std::size_t effectCount_ = 0;

    bool insideTransaction_ = false;
    bool evicting_ = false;  // over maxmemory, with more keys to evict next time
    bool clockFrozen_ = false;
    std::int64_t steadyMicros_ = 0;
    std::int64_t wallOffset_ = 0;  // unix time minus steady time
};

std::int64_t unixMillis();

// Feeds a command log into an engine. The commands between MULTI and EXEC are
// applied together when EXEC arrives, so a log that ends in between leaves no
// half-done transaction behind.
class LogReader {
public:
    explicit LogReader(Engine& engine) : engine_(engine) {}

    // Returns an error message, empty on success.
    std::string apply(Args args);
    bool insideTransaction() const { return transaction_.has_value(); }

private:
    Engine& engine_;
    Session session_;
    std::optional<std::vector<std::vector<std::string>>> transaction_;
};

}  // namespace mr
