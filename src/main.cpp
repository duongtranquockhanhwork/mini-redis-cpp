#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#include "core/engine.hpp"
#include "net/server.hpp"
#include "persistence/aof.hpp"
#include "replication/replication.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

namespace {

constexpr const char* kUsage =
    "usage: mini-redis [config-file] [--name value]...\n"
    "\n"
    "A config file has one \"name value\" per line, with the names below.\n"
    "\n"
    "  --bind 127.0.0.1             IPv4 address to listen on\n"
    "  --port 6379\n"
    "  --maxclients 10000\n"
    "  --requirepass \"\"             password that clients have to send\n"
    "  --status-page yes            show numbers at http://localhost:<port>/\n"
    "  --maxmemory 0                e.g. 100mb; 0 means no limit\n"
    "  --maxmemory-policy noeviction | allkeys-lru | allkeys-random |\n"
    "                     volatile-lru | volatile-ttl\n"
    "  --maxmemory-samples 5        keys compared per LRU eviction\n"
    "  --appendonly no              yes: persist every write to a log\n"
    "  --appendfilename appendonly.aof\n"
    "  --appendfsync everysec       always | everysec | no\n"
    "  --auto-aof-rewrite-percentage 100\n"
    "  --auto-aof-rewrite-min-size 64mb\n"
    "  --replicaof host port        start as a copy of another server\n"
    "  --masterauth \"\"              password of that server\n"
    "  --repl-backlog-size 1mb      changes kept for replicas that reconnect\n"
    "  --slowlog-log-slower-than 10000   in microseconds; -1 turns it off\n"
    "  --slowlog-max-len 128\n";

}  // namespace

int main(int argc, char** argv) {
    using namespace mr;
    Config config;
    int first = 1;
    if (argc > 1 && argv[1][0] != '-') {
        first = 2;
        if (const std::string error = config.loadFile(argv[1]); !error.empty()) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 2;
        }
    }
    while (first < argc) {
        const std::string_view name = argv[first++];
        if (name == "--help" || name == "-h") {
            std::fputs(kUsage, stdout);
            return 0;
        }
        bool ok = name.starts_with("--") && first < argc;
        std::string value = ok ? argv[first++] : "";
        // As in "--replicaof host port".
        while (ok && first < argc && argv[first][0] != '-') value.append(" ").append(argv[first++]);
        ok = ok && config.set(name.substr(2), value, false) == Config::SetResult::Ok;
        if (!ok) {
            std::fprintf(stderr, "bad option: %.*s %s\n\n%s", static_cast<int>(name.size()), name.data(),
                         value.c_str(), kUsage);
            return 2;
        }
    }

    Engine engine(std::move(config));
    Server server(engine);
    // Bind before touching the AOF: a second server started by mistake fails
    // here instead of appending to the first one's file.
    if (const std::string error = server.listen(); !error.empty()) {
        logLine(error);
        return 1;
    }

    std::unique_ptr<Aof> aof;
    if (engine.config().appendOnly) {
        aof = std::make_unique<Aof>(engine.config().appendFile, engine.config());
        const Aof::LoadResult loaded = aof->load(engine);
        if (!loaded.ok) {
            logLine(loaded.error);
            return 1;
        }
        if (loaded.truncatedBytes > 0) {
            logLine("dropped an incomplete command at the end of the AOF (" +
                    std::to_string(loaded.truncatedBytes) + " bytes)");
        }
        logLine("replayed " + std::to_string(loaded.commands) + " commands, " +
                std::to_string(engine.db().size()) + " keys");
        engine.attachAof(aof.get());
    }

    Replication replication(engine);
    engine.attachReplication(&replication);
    if (const std::string primary = engine.config().replicaOf; !primary.empty()) {
        const std::size_t space = primary.find(' ');
        const auto port = parseInt(primary.substr(std::min(space, primary.size() - 1) + 1));
        if (space == std::string::npos || !port || *port < 1 || *port > 65535) {
            logLine("replicaof: expected \"host port\", got \"" + primary + "\"");
            return 2;
        }
        replication.follow(primary.substr(0, space), static_cast<std::uint16_t>(*port));
    }
    return server.run();
}
