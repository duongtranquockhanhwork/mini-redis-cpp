#include <unistd.h>

#include <cstdio>

#include "commands/commands.hpp"
#include "core/memory_usage.hpp"
#include "persistence/aof.hpp"
#include "replication/replication.hpp"
#include "util/memory.hpp"

namespace mr {
namespace {

void configGet(Command& c) {
    std::vector<Config::Setting> found;
    for (auto& setting : c.engine.config().list()) {
        const auto matches = [&](std::string_view pattern) {
            return globMatch(toLower(pattern), setting.name);
        };
        const Args patterns = c.args.subspan(2);
        if (std::any_of(patterns.begin(), patterns.end(), matches)) found.push_back(std::move(setting));
    }
    c.reply.map(found.size());
    for (const auto& [name, value] : found) {
        c.reply.bulk(name);
        c.reply.bulk(value);
    }
}

void configSet(Command& c) {
    // All or nothing: try it on a copy first.
    Config changed = c.engine.config();
    for (std::size_t i = 2; i < c.args.size(); i += 2) {
        const std::string name(c.args[i].substr(0, 128));
        switch (changed.set(c.args[i], c.args[i + 1], true)) {
            case Config::SetResult::Ok: break;
            case Config::SetResult::UnknownName:
                return void(
                    c.fail("ERR Unknown option or number of arguments for CONFIG SET - '" + name + "'"));
            case Config::SetResult::InvalidValue:
                return void(c.fail("ERR CONFIG SET failed - invalid value for '" + name + "'"));
            case Config::SetResult::NotAtRuntime:
                return void(c.fail("ERR CONFIG SET failed - '" + name + "' can only be set at startup"));
        }
    }
    c.engine.config() = std::move(changed);
    c.engine.slowLog().trim(c.engine.config().slowLogLength);
    c.reply.ok();
}

void config(Command& c) {
    if (equalsIgnoreCase(c.args[1], "get") && c.args.size() >= 3) return configGet(c);
    if (equalsIgnoreCase(c.args[1], "set") && c.args.size() >= 4 && c.args.size() % 2 == 0)
        return configSet(c);
    if (equalsIgnoreCase(c.args[1], "resetstat") && c.args.size() == 2) {
        c.engine.resetStats();
        return c.reply.ok();
    }
    c.fail("ERR CONFIG supports GET <pattern> [...], SET <name> <value> [...] and RESETSTAT");
}

// The sections that INFO was asked for; all of them without arguments.
class InfoText {
public:
    explicit InfoText(Args wanted) : wanted_(wanted) {}

    // Returns whether the section should be filled in.
    bool section(std::string_view name) {
        const auto isWanted = [&](std::string_view arg) {
            return equalsIgnoreCase(arg, name) || equalsIgnoreCase(arg, "all") ||
                   equalsIgnoreCase(arg, "everything") ||
                   (equalsIgnoreCase(arg, "default") && name != "Commandstats");
        };
        const bool byDefault = wanted_.empty() && name != "Commandstats";
        if (!byDefault && std::none_of(wanted_.begin(), wanted_.end(), isWanted)) return false;
        if (!text_.empty()) text_ += "\r\n";
        text_.append("# ").append(name).append("\r\n");
        return true;
    }
    void line(std::string_view name, std::string_view value) {
        text_.append(name).append(":").append(value).append("\r\n");
    }
    template <std::integral T>
    void count(std::string_view name, T value) {
        line(name, std::to_string(value));
    }
    const std::string& text() const { return text_; }

private:
    Args wanted_;
    std::string text_;
};

void describeReplication(InfoText& out, const Replication& replication, std::int64_t now) {
    const ChangeStream& stream = replication.stream();
    const PrimaryLink* link = replication.link();
    out.line("role", link ? "slave" : "master");
    if (link) {
        out.line("master_host", link->host());
        out.count("master_port", link->port());
        out.line("master_link_status", link->state() == PrimaryLink::State::Following ? "up" : "down");
        out.count("master_last_io_seconds_ago", link->secondsSinceContact(now));
        out.count("master_sync_in_progress", int{link->state() == PrimaryLink::State::Copying});
        out.count("slave_repl_offset", stream.offset());
        out.count("slave_read_only", 1);
    }
    out.count("connected_slaves", replication.replicas().size());
    int number = 0;
    for (const auto& [session, replica] : replication.replicas()) {
        const bool online = replica.stage == Replication::Stage::Following;
        out.line("slave" + std::to_string(number++),
                 "ip=" + replica.host + ",port=" + std::to_string(replica.port) + ",state=" +
                     (online ? "online" : "wait_bgsave") + ",offset=" + std::to_string(replica.confirmed) +
                     ",lag=" + std::to_string((now - replica.lastSeen) / 1000));
    }
    out.line("master_replid", stream.id());
    out.line("master_replid2", stream.previousId().empty() ? std::string(40, '0') : stream.previousId());
    out.count("master_repl_offset", stream.offset());
    out.count("second_repl_offset",
              stream.previousId().empty() ? -1 : static_cast<std::int64_t>(stream.previousEnd()));
}

void info(Command& c) {
    Engine& e = c.engine;
    const Stats& s = e.stats();
    const Config& options = e.config();
    InfoText out(c.args.subspan(1));

    if (out.section("Server")) {
        const std::int64_t uptime = (c.db.now() - s.startedAt) / 1000;
        out.line("redis_version", kCompatibleVersion);
        out.line("redis_mode", "standalone");
        out.line("server_name", "mini-redis");
        out.line("mini_redis_version", MINI_REDIS_VERSION);
        out.count("process_id", ::getpid());
        out.count("tcp_port", options.port);
        out.count("uptime_in_seconds", uptime);
        out.count("uptime_in_days", uptime / 86400);
    }
    if (out.section("Clients")) {
        out.count("connected_clients", e.sessions().size());
        out.count("maxclients", options.maxClients);
        out.count("blocked_clients", e.blockedClients());
    }
    if (out.section("Memory")) {
        const std::size_t used = e.usedMemory();
        out.count("used_memory", used);
        out.line("used_memory_human", formatMemory(used));
        out.count("used_memory_rss", residentBytes());
        out.count("maxmemory", options.maxMemory);
        out.line("maxmemory_human", formatMemory(options.maxMemory));
        for (const auto& setting : options.list()) {
            if (setting.name == "maxmemory-policy") out.line("maxmemory_policy", setting.value);
        }
    }
    if (out.section("Persistence")) {
        out.count("loading", 0);
        out.count("aof_enabled", int{e.aof() != nullptr});
        if (const Aof* aof = e.aof()) {
            out.count("aof_rewrite_in_progress", int{aof->rewriting()});
            out.count("aof_current_size", aof->size());
            out.count("aof_base_size", aof->baseSize());
            out.count("aof_rewrites", aof->rewriteCount());
            out.line("aof_last_write_status", aof->healthy() ? "ok" : "err");
        }
    }
    if (out.section("Stats")) {
        out.count("total_connections_received", s.totalConnections);
        out.count("total_commands_processed", s.totalCommands);
        out.count("instantaneous_ops_per_sec", e.commandsPerSecond());
        out.count("total_net_input_bytes", s.bytesReceived);
        out.count("total_net_output_bytes", s.bytesSent);
        out.count("expired_keys", s.expiredKeys);
        out.count("evicted_keys", s.evictedKeys);
        out.count("keyspace_hits", s.keyspaceHits);
        out.count("keyspace_misses", s.keyspaceMisses);
    }
    if (const Replication* replication = e.replication(); replication && out.section("Replication")) {
        describeReplication(out, *replication, c.db.now());
    }
    if (out.section("Commandstats")) {
        e.commands().forEach([&](const auto& entry) {
            const auto& [calls, micros] = std::pair(entry.value.calls, entry.value.micros);
            if (calls == 0) return;
            char average[32];
            std::snprintf(average, sizeof average, "%.2f",
                          static_cast<double>(micros) / static_cast<double>(calls));
            out.line("cmdstat_" + entry.key, "calls=" + std::to_string(calls) + ",usec=" +
                                                 std::to_string(micros) + ",usec_per_call=" + average);
        });
    }
    if (out.section("Keyspace") && c.db.size() > 0) {
        out.line("db0", "keys=" + std::to_string(c.db.size()) +
                            ",expires=" + std::to_string(c.db.expiringCount()) + ",avg_ttl=0");
    }
    c.reply.text(out.text());
}

void bgrewriteaof(Command& c) {
    Aof* aof = c.engine.aof();
    if (aof == nullptr) return void(c.fail("ERR append only file is disabled"));
    if (aof->rewriting()) {
        return void(c.fail("ERR Background append only file rewriting already in progress"));
    }
    if (!aof->startRewrite(c.db)) return void(c.fail("ERR " + aof->lastError()));
    c.reply.simple("Background append only file rewriting started");
}

void shutdown(Command& c) {
    c.engine.shutdownRequested = true;
    c.session.closeAfterReply = true;
}

void time(Command& c) {
    const std::int64_t now = c.engine.unixMicros();
    c.reply.array(2);
    c.reply.bulk(std::to_string(now / 1'000'000));
    c.reply.bulk(std::to_string(now % 1'000'000));
}

void slowlog(Command& c) {
    SlowLog& slowLog = c.engine.slowLog();
    const auto action = c.args[1];
    if (equalsIgnoreCase(action, "len") && c.args.size() == 2)
        return c.reply.integer(slowLog.newestFirst().size());
    if (equalsIgnoreCase(action, "reset") && c.args.size() == 2) {
        slowLog.clear();
        return c.reply.ok();
    }
    if (!equalsIgnoreCase(action, "get") || c.args.size() > 3) {
        return void(c.fail("ERR SLOWLOG supports GET [count], LEN and RESET"));
    }
    std::int64_t count = 10;
    if (c.args.size() == 3 && !c.parse(c.args[2], count)) return;
    if (count < -1) return void(c.fail("ERR count should be greater than or equal to -1"));
    const auto& items = slowLog.newestFirst();
    const std::size_t shown =
        count == -1 ? items.size() : std::min(static_cast<std::size_t>(count), items.size());
    c.reply.array(shown);
    for (std::size_t i = 0; i < shown; ++i) {
        const SlowLog::Item& item = items[i];
        c.reply.array(6);
        c.reply.integer(item.id);
        c.reply.integer(item.unixSeconds);
        c.reply.integer(item.micros);
        c.reply.array(item.args.size());
        for (const auto& arg : item.args) c.reply.bulk(arg);
        c.reply.bulk(item.address);
        c.reply.bulk(item.clientName);
    }
}

void monitor(Command& c) {
    c.engine.setMonitoring(c.session, true);
    c.reply.ok();
}

void memory(Command& c) {
    const bool withSamples = c.args.size() == 5 && equalsIgnoreCase(c.args[3], "samples");
    if (!equalsIgnoreCase(c.args[1], "usage") || (c.args.size() != 3 && !withSamples)) {
        return void(c.fail("ERR MEMORY supports USAGE <key>"));
    }
    Keyspace::Entry* entry = c.db.peek(c.args[2]);
    entry ? c.reply.integer(memoryUsage(*entry)) : c.reply.null();
}

constexpr CommandSpec kSpecs[] = {
    {"command", -1, kRead, commandCommand,
     "[COUNT|LIST|INFO [command-name [command-name ...]]|DOCS [command-name [command-name ...]]]",
     "What commands there are"},
    {"config", -2, kAdmin, config, "<GET pattern [pattern ...]|SET name value [name value ...]|RESETSTAT>",
     "Reads and changes settings"},
    {"info", -1, kRead, info, "[section [section ...]]", "State and statistics of the server"},
    {"bgrewriteaof", 1, kNotInMulti, bgrewriteaof, "", "Rewrites the append-only file as short as possible"},
    {"shutdown", -1, kNotInMulti, shutdown, "[NOSAVE|SAVE]", "Stops the server"},
    {"time", 1, kRead, time, "", "The server's clock: unix seconds and microseconds"},
    {"slowlog", -2, kRead, slowlog, "<GET [count]|LEN|RESET>", "The latest commands that took long"},
    {"monitor", 1, kAdmin | kNotInMulti, monitor, "", "Shows every command as it is executed"},
    {"memory", -2, kRead, memory, "<USAGE key>", "How much memory a key takes up"},
};

}  // namespace

std::span<const CommandSpec> serverCommands() { return kSpecs; }

}  // namespace mr
