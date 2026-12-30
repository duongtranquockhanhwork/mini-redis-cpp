#include "core/engine.hpp"

#include <algorithm>
#include <chrono>

#include "commands/commands.hpp"
#include "persistence/aof.hpp"
#include "replication/replication.hpp"
#include "util/memory.hpp"
#include "util/strings.hpp"

namespace mr {
namespace {

std::int64_t readSteadyMicros() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

std::int64_t readUnixMicros() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}

}  // namespace

std::int64_t unixMillis() { return readUnixMicros() / 1000; }

bool Command::parse(std::string_view text, std::int64_t& value) {
    const auto parsed = parseInt(text);
    if (!parsed) return fail("ERR value is not an integer or out of range");
    value = *parsed;
    return true;
}

bool Command::parse(std::string_view text, double& value) {
    const auto parsed = parseDouble(text);
    if (!parsed) return fail("ERR value is not a valid float");
    value = *parsed;
    return true;
}

bool Command::parsePositive(std::string_view text, std::int64_t& value) {
    const auto parsed = parseInt(text);
    if (!parsed || *parsed < 0) return fail("ERR value is out of range, must be positive");
    value = *parsed;
    return true;
}

bool Command::wrongArity() {
    return fail("ERR wrong number of arguments for '" + toLower(args[0]) + "' command");
}

void Command::countLookup(bool hit) { ++(hit ? engine.stats().keyspaceHits : engine.stats().keyspaceMisses); }

void Command::changed(std::string_view key) {
    modified = true;
    engine.keyChanged(key);
}

void Command::waitFor(Args keys, std::int64_t timeoutMillis) {
    if (!mayWait) return reply.nullArray();
    wait.emplace();
    wait->keys.assign(keys.begin(), keys.end());
    wait->deadline = timeoutMillis == 0 ? 0 : db.now() + timeoutMillis;
}

Engine::Engine(Config config) : config_(std::move(config)) {
    for (const CommandGroup& group : commandGroups()) {
        for (const CommandSpec& spec : group.commands) {
            commands_.findOrInsert(spec.name).first->value = {spec, group.name};
        }
    }

    syncClock();
    stats_.startedAt = db_.now();
    // Expiry and eviction are decided here and now, so the log has to spell
    // them out: a replay at another time would decide differently.
    db_.onRemoved = [this](std::string_view key, Keyspace::Removal reason) {
        ++(reason == Keyspace::Removal::Expired ? stats_.expiredKeys : stats_.evictedKeys);
        const std::string_view del[] = {"DEL", key};
        log(del);
        keyChanged(key);
    };
}

void Engine::freezeClock(std::int64_t now) {
    clockFrozen_ = true;
    wallOffset_ = now * 1000 - steadyMicros_;
    db_.setNow(now);
}

void Engine::syncClock() {
    if (!clockFrozen_) wallOffset_ = readUnixMicros() - readSteadyMicros();
    refreshClock();
}

void Engine::refreshClock() {
    if (clockFrozen_) return;
    steadyMicros_ = readSteadyMicros();
    db_.setNow(unixMicros() / 1000);
}

void Engine::open(Session& session) {
    session.connectedAt = session.lastActiveAt = db_.now();
    session.authenticated = config_.password.empty();
    sessions_.emplace(session.id, &session);
}

void Engine::close(Session& session) {
    pubsub_.removeSession(session);
    waiting_.leave(session);
    unwatchAll(session);
    setMonitoring(session, false);
    if (replication_) replication_->remove(session);
    sessions_.erase(session.id);
}

std::size_t Engine::clientCount() const {
    return sessions_.size() - (replication_ ? replication_->replicas().size() : 0);
}

std::size_t Engine::usedMemory() const {
    // Evicting writes DELs to the AOF and to the replicas. If those buffers
    // counted, freeing memory would use memory and eviction could chase its own
    // tail.
    const std::size_t total = allocatedBytes();
    const std::size_t buffers =
        (aof_ ? aof_->bufferedCapacity() : 0) + (replication_ ? replication_->memory() : 0);
    return total > buffers ? total - buffers : 0;
}

bool Engine::overMemoryLimit() const {
    // A replica holds whatever its primary does; evicting is up to that one.
    if (replication_ && replication_->link()) return false;
    return config_.maxMemory > 0 && usedMemory() > config_.maxMemory;
}

bool Engine::makeRoom() {
    if (!overMemoryLimit()) return true;
    const std::int64_t stopAt = readSteadyMicros() + 500;
    for (int evicted = 0; overMemoryLimit(); ++evicted) {
        if (!db_.evictOne(config_.evictionPolicy, config_.evictionSamples)) return false;
        if (evicted % 16 == 15 && readSteadyMicros() > stopAt) return true;
    }
    return true;
}

void Engine::housekeeping() {
    // All of it is bounded, so a million keys expiring together are spread over
    // many rounds with client commands served in between.
    constexpr std::size_t kExpirePerRound = 200;
    constexpr std::size_t kRehashPerRound = 100;
    refreshClock();
    db_.expireDue(kExpirePerRound);
    db_.rehashStep(kRehashPerRound);
    evicting_ = overMemoryLimit() && makeRoom();
    while (Session* session = waiting_.takeTimedOut(db_.now())) retry(*session, false);
    commitLog(false);
}

std::optional<std::int64_t> Engine::idleMillis() const {
    if (evicting_) return 0;
    std::optional<std::int64_t> idle;
    const auto within = [&](std::int64_t millis) { idle = std::min(idle.value_or(millis), millis); };
    const std::int64_t now = clockFrozen_ ? db_.now() : unixMillis();
    for (const auto deadline : {db_.nextDeadline(), waiting_.nextDeadline()}) {
        if (deadline) within(std::max<std::int64_t>(*deadline - now, 0));
    }
    if (db_.rehashing()) within(1);
    return idle;
}

Engine::Registered* Engine::lookup(Args args, std::string& error) {
    // Longest command name is far below this; avoids lowering huge garbage.
    const std::string name = toLower(args[0].substr(0, 64));
    auto* entry = commands_.find(name);
    if (entry == nullptr) {
        error =
            "ERR unknown command '" + std::string(args[0].substr(0, 128)) + "', with args beginning with: ";
        std::string shown;
        for (std::size_t i = 1; i < args.size() && shown.size() < 128; ++i) {
            shown.append("'").append(args[i].substr(0, 128 - shown.size())).append("' ");
        }
        error += shown;
        return nullptr;
    }
    const int arity = entry->value.spec.arity;
    const auto count = static_cast<int>(args.size());
    if (arity >= 0 ? count != arity : count < -arity) {
        error = "ERR wrong number of arguments for '" + name + "' command";
        return nullptr;
    }
    return &entry->value;
}

std::string Engine::refusal(const Session& session, const Registered& command) {
    const CommandSpec& spec = command.spec;
    unsigned flags = spec.flags;
    if (!session.authenticated && !(flags & kBeforeAuth)) return "NOAUTH Authentication required.";
    if (session.transaction) {
        if (flags & kNotInMulti) return "ERR Command not allowed inside a transaction";
        if (spec.name == "exec") flags |= session.transaction->flags;
    }
    if (session.subscriptionCount() > 0 && !session.resp3 && !(flags & kWhileSubscribed)) {
        return "ERR Can't execute '" + std::string(spec.name) +
               "': only (P|S)SUBSCRIBE / (P|S)UNSUBSCRIBE / PING / QUIT / RESET are allowed in this context";
    }
    const bool usesData = command.group != "connection" && command.group != "server" &&
                          command.group != "replication" && command.group != "pubsub";
    if (usesData && session.isReplica) return "ERR Replica can't interact with the keyspace";
    if (replication_ && replication_->link()) {
        if (flags & kWrite) return "READONLY You can't write against a read only replica.";
        if (usesData && !replication_->hasDataset()) {
            return "LOADING The server is copying the dataset of its primary";
        }
    }
    if ((flags & kWrite) && aof_ && !aof_->healthy()) {
        return "MISCONF Errors writing to the AOF file: " + aof_->lastError();
    }
    if ((flags & kGrows) && !makeRoom()) return "OOM command not allowed when used memory > 'maxmemory'.";
    return {};
}

void Engine::execute(Session& session, Args args) {
    ++stats_.totalCommands;
    stats_.commandRate.count(db_.now() / 1000);
    session.lastActiveAt = db_.now();

    std::string error;
    Registered* command = lookup(args, error);
    if (command) {
        session.lastCommand = command->spec.name;
        error = refusal(session, *command);
    }
    if (!error.empty()) {
        if (session.transaction && command && command->spec.name == "exec") {
            session.transaction.reset();
            unwatchAll(session);
            error = "EXECABORT Transaction discarded because of: " + error;
        } else if (session.transaction) {
            session.transaction->broken = true;
        }
        session.reply().error(error);
        return commitLog(false);  // refusing may have evicted something first
    }

    if (session.transaction && !(command->spec.flags & kNotQueued)) {
        session.transaction->commands.emplace_back(args.begin(), args.end());
        session.transaction->flags |= command->spec.flags;
        return session.reply().simple("QUEUED");
    }
    session.running = true;
    run(session, *command, args);
    session.running = false;
    if (!session.afterReply.empty()) {
        session.out.append(session.afterReply.view());
        session.afterReply.clear();
    }
    commitLog(false);
    serveWaiting();
}

void Engine::run(Session& session, Registered& entry, Args args) {
    if (!monitors_.empty() && !(entry.spec.flags & kAdmin)) showToMonitors(session, args);
    // The clock is read once per command: the end of one is the start of the next.
    const std::int64_t start = steadyMicros_;

    Command command{*this, db_, session, args, session.reply(), !insideTransaction_};
    entry.spec.run(command);
    if (command.modified) {
        if (command.logAs.empty()) {
            log(args);
        } else {
            const std::vector<std::string_view> views(command.logAs.begin(), command.logAs.end());
            log(views);
        }
    }
    if (command.wait) {
        session.blocked = std::move(command.wait);
        session.blocked->command = &entry.spec;
        session.blocked->args.assign(args.begin(), args.end());
        waiting_.enter(session);
    }

    refreshClock();
    const std::int64_t micros = std::max<std::int64_t>(steadyMicros_ - start, 0);
    ++entry.calls;
    entry.micros += static_cast<std::uint64_t>(micros);
    if (config_.slowLogMicros >= 0 && micros >= config_.slowLogMicros && !(entry.spec.flags & kAdmin)) {
        slowLog_.add(db_.now() / 1000, micros, args, session);
        slowLog_.trim(config_.slowLogLength);
    }
}

void Engine::runTransaction(Session& session, const Transaction& transaction) {
    commitLog(false);
    insideTransaction_ = true;
    session.reply().array(transaction.commands.size());
    for (const auto& words : transaction.commands) {
        const std::vector<std::string_view> args(words.begin(), words.end());
        run(session, commands_.find(toLower(args[0]))->value, args);
    }
    insideTransaction_ = false;
    commitLog(true);
}

bool Engine::retry(Session& session, bool mayWait) {
    const BlockedCommand& blocked = *session.blocked;
    const std::vector<std::string_view> args(blocked.args.begin(), blocked.args.end());
    Command command{*this, db_, session, args, session.reply(), mayWait, /*retrying=*/true};
    blocked.command->run(command);
    if (command.wait) return false;
    if (command.modified) {
        const std::vector<std::string_view> views(command.logAs.begin(), command.logAs.end());
        log(views.empty() ? Args(args) : Args(views));
    }
    waiting_.leave(session);
    session.onOutput();
    return true;
}

// Runs the blocked commands again whose keys have changed. That may change more
// keys (BLMOVE), hence the loop.
void Engine::serveWaiting() {
    while (const auto key = waiting_.takeChangedKey()) {
        for (Session* session : waiting_.waitingFor(*key)) {
            if (db_.peek(*key) == nullptr) break;  // the earlier ones took everything
            if (session->blocked) retry(*session, true);
        }
    }
    commitLog(false);
}

void Engine::unblock(Session& session, std::string_view error) {
    if (error.empty()) {
        retry(session, false);
        return commitLog(false);
    }
    session.reply().error(error);
    waiting_.leave(session);
    session.onOutput();
}

void Engine::unblockAll(std::string_view error) {
    for (Session* session : waiting_.everyone()) unblock(*session, error);
}

void Engine::keyChanged(std::string_view key) {
    if (!watchers_.empty()) {
        if (const auto* sessions = watchers_.find(key)) {
            for (Session* session : *sessions) session->watchedKeyChanged = true;
        }
    }
    if (waiting_.size() > 0) waiting_.keyChanged(key);
}

void Engine::allKeysWillGo() {
    std::vector<std::string> watched;
    watchers_.forEach([&](std::string_view key, const auto&) { watched.emplace_back(key); });
    for (const std::string& key : watched) {
        if (db_.peek(key)) keyChanged(key);
    }
}

void Engine::watch(Session& session, std::string_view key) {
    db_.peek(key);  // if it has expired, let that happen now rather than count as a change later
    if (session.watched.emplace(key).second) watchers_.add(key, session);
}

void Engine::unwatchAll(Session& session) {
    for (const std::string& key : session.watched) watchers_.remove(key, session);
    session.watched.clear();
    session.watchedKeyChanged = false;
}

bool Engine::watchedKeyChanged(Session& session) {
    // Expiring is a change too, even if nobody has noticed it yet. Looking at
    // the key reports it.
    for (const std::string& key : session.watched) db_.peek(key);
    return session.watchedKeyChanged;
}

bool Engine::isRecording() const { return aof_ || (replication_ && replication_->recording()); }

void Engine::log(Args args) {
    if (!isRecording()) return;
    encodeCommand(effects_, args);
    ++effectCount_;
}

void Engine::commitLog(bool asTransaction) {
    if (effectCount_ == 0) return;
    // Nobody must ever see half a transaction, neither after a crash nor on a
    // replica.
    const auto write = [this](std::string_view bytes) {
        if (aof_) aof_->append(bytes);
        if (replication_ && replication_->recording()) replication_->append(bytes);
    };
    const bool wrap = asTransaction && effectCount_ > 1;
    if (wrap) write("*1\r\n$5\r\nMULTI\r\n");
    write(effects_.view());
    if (wrap) write("*1\r\n$4\r\nEXEC\r\n");
    effects_.clear();
    effectCount_ = 0;
}

void Engine::forward(Args args) {
    if (replication_ == nullptr || !replication_->recording()) return;
    Buffer encoded;
    encodeCommand(encoded, args);
    replication_->append(encoded.view());
}

void Engine::resetStats() {
    stats_ = Stats{.startedAt = stats_.startedAt};
    commands_.forEach([](auto& entry) { entry.value.calls = entry.value.micros = 0; });
}

void Engine::setMonitoring(Session& session, bool on) {
    if (session.monitoring == on) return;
    session.monitoring = on;
    if (on)
        monitors_.push_back(&session);
    else
        std::erase(monitors_, &session);
}

void Engine::showToMonitors(const Session& session, Args args) {
    const std::int64_t now = unixMicros();
    std::string line = std::to_string(now / 1'000'000) + ".";
    const std::string fraction = std::to_string(now % 1'000'000);
    line.append(6 - fraction.size(), '0').append(fraction);
    line.append(" [0 ").append(session.address).append("]");
    for (const auto arg : args) line.append(" ").append(quoted(arg));
    for (Session* monitor : monitors_) {
        monitor->message().simple(line);
        monitor->onOutput();
    }
}

std::string Engine::replay(Session& session, Args args) {
    std::string error;
    Registered* entry = lookup(args, error);
    if (entry == nullptr) return error;
    if (!(entry->spec.flags & kWrite)) return "not a write command: " + std::string(entry->spec.name);
    session.out.clear();
    Command command{*this, db_, session, args, session.reply()};
    entry->spec.run(command);
    const std::string_view reply = session.out.view();
    if (!reply.starts_with('-')) return {};
    return std::string(reply.substr(1, reply.size() - 3));
}

std::string LogReader::apply(Args args) {
    if (equalsIgnoreCase(args[0], "multi")) {
        if (transaction_) return "MULTI inside MULTI";
        transaction_.emplace();
        return {};
    }
    if (equalsIgnoreCase(args[0], "exec")) {
        if (!transaction_) return "EXEC without MULTI";
        const auto commands = std::move(*transaction_);
        transaction_.reset();
        for (const auto& words : commands) {
            const std::vector<std::string_view> views(words.begin(), words.end());
            if (std::string error = engine_.replay(session_, views); !error.empty()) return error;
        }
        return {};
    }
    if (!transaction_) return engine_.replay(session_, args);
    transaction_->emplace_back(args.begin(), args.end());
    return {};
}

}  // namespace mr
