#include <unistd.h>

#include "commands/commands.hpp"
#include "persistence/aof.hpp"
#include "util/memory.hpp"

namespace mr {
namespace {

void ping(Command& c) {
    if (c.args.size() > 2) return void(c.fail("ERR wrong number of arguments for 'ping' command"));
    if (c.session.subscriptionCount() > 0) {
        // In pub/sub mode every reply has to look like a message.
        reply::array(c.out, 2);
        reply::bulk(c.out, "pong");
        return reply::bulk(c.out, c.args.size() == 2 ? c.args[1] : "");
    }
    c.args.size() == 2 ? reply::bulk(c.out, c.args[1]) : reply::simple(c.out, "PONG");
}

void echo(Command& c) { reply::bulk(c.out, c.args[1]); }

void quit(Command& c) {
    reply::ok(c.out);
    c.session.closeAfterReply = true;
}

void select(Command& c) {
    if (c.args[1] != "0") return void(c.fail("ERR DB index is out of range"));
    reply::ok(c.out);
}

// Only RESP2 is spoken. NOPROTO is the documented answer that makes newer
// client libraries fall back to it.
void hello(Command& c) {
    if (c.args.size() > 1 && c.args[1] != "2") return void(c.fail("NOPROTO unsupported protocol version"));
    if (c.args.size() > 2) return void(c.syntaxError());
    reply::array(c.out, 8);
    reply::bulk(c.out, "server");
    reply::bulk(c.out, "mini-redis");
    reply::bulk(c.out, "proto");
    reply::integer(c.out, 2);
    reply::bulk(c.out, "id");
    reply::integer(c.out, static_cast<std::int64_t>(c.session.id));
    reply::bulk(c.out, "mode");
    reply::bulk(c.out, "standalone");
}

void client(Command& c) {
    const auto action = c.args[1];
    if (equalsIgnoreCase(action, "id") && c.args.size() == 2) {
        reply::integer(c.out, static_cast<std::int64_t>(c.session.id));
    } else if (equalsIgnoreCase(action, "getname") && c.args.size() == 2) {
        c.session.name.empty() ? reply::null(c.out) : reply::bulk(c.out, c.session.name);
    } else if (equalsIgnoreCase(action, "setname") && c.args.size() == 3) {
        c.session.name = c.args[2];
        reply::ok(c.out);
    } else if (equalsIgnoreCase(action, "setinfo") && c.args.size() == 4) {
        reply::ok(c.out);  // sent by client libraries on connect; informational
    } else {
        c.fail("ERR unknown subcommand or wrong number of arguments for 'client' command");
    }
}

// redis-cli asks for command docs on startup and copes with an empty answer.
void commandInfo(Command& c) {
    if (c.args.size() > 1 && equalsIgnoreCase(c.args[1], "count")) {
        return reply::integer(c.out, static_cast<std::int64_t>(c.engine.commandCount()));
    }
    reply::array(c.out, 0);
}

void config(Command& c) {
    if (equalsIgnoreCase(c.args[1], "get") && c.args.size() == 3) {
        std::vector<Config::Setting> found;
        for (auto& setting : c.engine.config().list()) {
            if (globMatch(toLower(c.args[2]), setting.name)) found.push_back(std::move(setting));
        }
        reply::array(c.out, found.size() * 2);
        for (const auto& [name, value] : found) {
            reply::bulk(c.out, name);
            reply::bulk(c.out, value);
        }
        return;
    }
    if (!equalsIgnoreCase(c.args[1], "set") || c.args.size() != 4) {
        return void(c.fail("ERR CONFIG supports GET <pattern> and SET <name> <value>"));
    }
    const std::string name(c.args[2].substr(0, 128));
    switch (c.engine.config().set(c.args[2], c.args[3], true)) {
        case Config::SetResult::Ok: return reply::ok(c.out);
        case Config::SetResult::UnknownName:
            return void(c.fail("ERR Unknown option or number of arguments for CONFIG SET - '" + name + "'"));
        case Config::SetResult::InvalidValue:
            return void(c.fail("ERR CONFIG SET failed - invalid value for '" + name + "'"));
        case Config::SetResult::NotAtRuntime:
            return void(c.fail("ERR CONFIG SET failed - '" + name + "' can only be set at startup"));
    }
}

void info(Command& c) {
    Engine& e = c.engine;
    const Stats& s = e.stats();
    const std::size_t used = e.usedMemory();
    std::string text;
    const auto line = [&](std::string_view name, const std::string& value) {
        text.append(name).append(":").append(value).append("\r\n");
    };
    const auto count = [&](std::string_view name, std::uint64_t value) { line(name, std::to_string(value)); };

    text += "# Server\r\n";
    line("server_name", "mini-redis");
    line("version", MINI_REDIS_VERSION);
    count("process_id", static_cast<std::uint64_t>(getpid()));
    count("tcp_port", e.config().port);
    count("uptime_in_seconds", static_cast<std::uint64_t>((c.db.now() - s.startedAt) / 1000));
    text += "\r\n# Clients\r\n";
    count("connected_clients", s.connectedClients);
    count("maxclients", e.config().maxClients);
    text += "\r\n# Memory\r\n";
    count("used_memory", used);
    line("used_memory_human", formatMemory(used));
    count("used_memory_rss", residentBytes());
    count("maxmemory", e.config().maxMemory);
    for (const auto& setting : e.config().list()) {
        if (setting.name == "maxmemory-policy") line("maxmemory_policy", setting.value);
    }
    text += "\r\n# Persistence\r\n";
    count("aof_enabled", e.aof() != nullptr);
    if (Aof* aof = e.aof()) {
        count("aof_rewrite_in_progress", aof->rewriting());
        count("aof_current_size", aof->size());
        count("aof_base_size", aof->baseSize());
        count("aof_rewrites", aof->rewriteCount());
        line("aof_last_write_status", aof->healthy() ? "ok" : "err");
    }
    text += "\r\n# Stats\r\n";
    count("total_connections_received", s.totalConnections);
    count("total_commands_processed", s.totalCommands);
    count("expired_keys", s.expiredKeys);
    count("evicted_keys", s.evictedKeys);
    count("keyspace_hits", s.keyspaceHits);
    count("keyspace_misses", s.keyspaceMisses);
    text += "\r\n# Keyspace\r\n";
    if (c.db.size() > 0) {
        line("db0",
             "keys=" + std::to_string(c.db.size()) + ",expires=" + std::to_string(c.db.expiringCount()));
    }
    reply::bulk(c.out, text);
}

void bgrewriteaof(Command& c) {
    Aof* aof = c.engine.aof();
    if (aof == nullptr) return void(c.fail("ERR append only file is disabled"));
    if (aof->rewriting()) {
        return void(c.fail("ERR Background append only file rewriting already in progress"));
    }
    if (!aof->startRewrite(c.db)) return void(c.fail("ERR " + aof->lastError()));
    reply::simple(c.out, "Background append only file rewriting started");
}

void shutdown(Command& c) {
    c.engine.shutdownRequested = true;
    c.session.closeAfterReply = true;
}

void time(Command& c) {
    const std::int64_t now = c.db.now();
    reply::array(c.out, 2);
    reply::bulk(c.out, std::to_string(now / 1000));
    reply::bulk(c.out, std::to_string(now % 1000 * 1000));
}

constexpr CommandSpec kSpecs[] = {
    {"ping", -1, kWhileSubscribed, ping},
    {"echo", 2, kRead, echo},
    {"quit", -1, kWhileSubscribed, quit},
    {"select", 2, kRead, select},
    {"hello", -1, kRead, hello},
    {"client", -2, kRead, client},
    {"command", -1, kRead, commandInfo},
    {"config", -3, kRead, config},
    {"info", -1, kRead, info},
    {"bgrewriteaof", 1, kRead, bgrewriteaof},
    {"shutdown", -1, kRead, shutdown},
    {"time", 1, kRead, time},
};

}  // namespace

std::span<const CommandSpec> serverCommands() { return kSpecs; }

}  // namespace mr
