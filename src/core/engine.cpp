#include "core/engine.hpp"

#include <chrono>

#include "commands/commands.hpp"
#include "persistence/aof.hpp"
#include "util/memory.hpp"
#include "util/strings.hpp"

namespace mr {

std::int64_t unixMillis() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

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

void Command::countLookup(bool hit) { ++(hit ? engine.stats().keyspaceHits : engine.stats().keyspaceMisses); }

Engine::Engine(Config config) : config_(std::move(config)) {
    for (const auto specs : {keyCommands(), stringCommands(), listCommands(), hashCommands(), setCommands(),
                             zsetCommands(), pubsubCommands(), serverCommands()}) {
        for (const CommandSpec& spec : specs) commands_.findOrInsert(spec.name).first->value = spec;
    }

    refreshClock();
    stats_.startedAt = db_.now();
    // Expiry and eviction are decided here and now, so the log has to spell
    // them out: a replay at another time would decide differently.
    db_.onRemoved = [this](std::string_view key, Keyspace::Removal reason) {
        ++(reason == Keyspace::Removal::Expired ? stats_.expiredKeys : stats_.evictedKeys);
        const std::string_view del[] = {"DEL", key};
        log(del);
    };
}

void Engine::freezeClock(std::int64_t now) {
    clockFrozen_ = true;
    db_.setNow(now);
}

void Engine::refreshClock() {
    if (!clockFrozen_) db_.setNow(unixMillis());
}

std::size_t Engine::usedMemory() const {
    // Evicting writes DELs to the AOF buffer. If that buffer counted, freeing
    // memory would use memory and eviction could chase its own tail.
    const std::size_t total = allocatedBytes();
    const std::size_t aof = aof_ ? aof_->bufferedCapacity() : 0;
    return total > aof ? total - aof : 0;
}

bool Engine::makeRoom() {
    if (!overMemoryLimit()) return true;
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::microseconds(500);
    for (int evicted = 0; overMemoryLimit(); ++evicted) {
        if (!db_.evictOne(config_.evictionPolicy, config_.evictionSamples)) return false;
        if (evicted % 16 == 15 && Clock::now() > deadline) return true;
    }
    return true;
}

void Engine::log(Args args) {
    if (aof_) aof_->append(args);
}

const CommandSpec* Engine::lookup(Args args, Buffer& out) {
    // Longest command name is far below this; avoids lowering huge garbage.
    const std::string name = toLower(args[0].substr(0, 64));
    auto* entry = commands_.find(name);
    if (entry == nullptr) {
        reply::error(out, "ERR unknown command '" + std::string(args[0].substr(0, 128)) + "'");
        return nullptr;
    }
    const CommandSpec& spec = entry->value;
    const auto count = static_cast<int>(args.size());
    if (spec.arity >= 0 ? count != spec.arity : count < -spec.arity) {
        reply::error(out, "ERR wrong number of arguments for '" + name + "' command");
        return nullptr;
    }
    return &spec;
}

void Engine::execute(Session& session, Args args) {
    refreshClock();
    ++stats_.totalCommands;
    const CommandSpec* spec = lookup(args, session.out);
    if (spec == nullptr) return;

    if (session.subscriptionCount() > 0 && !(spec->flags & kWhileSubscribed)) {
        reply::error(session.out, "ERR Can't execute '" + std::string(spec->name) +
                                      "': only (P)SUBSCRIBE / (P)UNSUBSCRIBE / PING / QUIT are "
                                      "allowed in this context");
        return;
    }
    if ((spec->flags & kWrite) && aof_ && !aof_->healthy()) {
        reply::error(session.out, "MISCONF Errors writing to the AOF file: " + aof_->lastError());
        return;
    }
    if ((spec->flags & kGrows) && !makeRoom()) {
        reply::error(session.out, "OOM command not allowed when used memory > 'maxmemory'.");
        return;
    }

    Command command{*this, db_, session, session.out, args, false, {}};
    spec->run(command);

    if (command.changed) {
        if (command.logAs.empty()) {
            log(args);
        } else {
            const std::vector<std::string_view> views(command.logAs.begin(), command.logAs.end());
            log(views);
        }
    }
}

std::string Engine::replay(Args args) {
    Buffer& out = replaySession_.out;
    out.clear();
    if (const CommandSpec* spec = lookup(args, out)) {
        if (!(spec->flags & kWrite)) return "not a write command: " + std::string(spec->name);
        Command command{*this, db_, replaySession_, out, args, false, {}};
        spec->run(command);
    }
    const std::string_view reply = out.view();
    if (!reply.starts_with('-')) return {};
    return std::string(reply.substr(1, reply.size() - 3));
}

}  // namespace mr
