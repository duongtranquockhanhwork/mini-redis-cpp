#include "replication/replication.hpp"

#include "commands/commands.hpp"

namespace mr {
namespace {

// Only the server has a Replication; an Engine alone, as in the unit tests,
// has none.
Replication* replicationOf(Command& c) {
    if (c.engine.replication() == nullptr) c.fail("ERR replication is not available");
    return c.engine.replication();
}

void replicaof(Command& c) {
    Replication* replication = replicationOf(c);
    if (replication == nullptr) return;
    if (equalsIgnoreCase(c.args[1], "no") && equalsIgnoreCase(c.args[2], "one")) {
        replication->stopFollowing();
        return c.reply.ok();
    }
    const auto port = parseInt(c.args[2]);
    if (!port || *port < 1 || *port > 65535) return void(c.fail("ERR Invalid master port"));
    replication->follow(std::string(c.args[1]), static_cast<std::uint16_t>(*port));
    c.reply.ok();
}

// Sent by replicas: REPLCONF listening-port <port> before PSYNC, and
// REPLCONF ACK <offset> every second after it.
void replconf(Command& c) {
    Replication* replication = replicationOf(c);
    if (replication == nullptr) return;
    for (std::size_t i = 1; i + 1 < c.args.size(); i += 2) {
        const auto value = parseInt(c.args[i + 1]);
        if (equalsIgnoreCase(c.args[i], "ack")) {
            if (value && *value >= 0) replication->confirm(c.session, static_cast<std::uint64_t>(*value));
            return;  // has no answer
        }
        if (equalsIgnoreCase(c.args[i], "listening-port") && value && *value > 0 && *value <= 65535) {
            replication->announcePort(c.session, static_cast<std::uint16_t>(*value));
        }
    }
    c.reply.ok();
}

void psync(Command& c) {
    Replication* replication = replicationOf(c);
    if (replication == nullptr || c.session.isReplica) return;
    const auto offset = parseInt(c.args[2]);
    if (!offset || *offset < 0) return void(c.fail("ERR invalid offset"));
    replication->addReplica(c.session, c.args[1], static_cast<std::uint64_t>(*offset));
}

void role(Command& c) {
    const Replication* replication = replicationOf(c);
    if (replication == nullptr) return;
    if (const PrimaryLink* link = replication->link()) {
        constexpr std::string_view kStates[] = {"connect", "connecting", "handshake", "sync", "connected"};
        c.reply.array(5);
        c.reply.bulk("slave");
        c.reply.bulk(link->host());
        c.reply.integer(link->port());
        c.reply.bulk(kStates[static_cast<std::size_t>(link->state())]);
        return c.reply.integer(replication->stream().offset());
    }
    c.reply.array(3);
    c.reply.bulk("master");
    c.reply.integer(replication->stream().offset());
    c.reply.array(replication->replicas().size());
    for (const auto& [session, replica] : replication->replicas()) {
        c.reply.array(3);
        c.reply.bulk(replica.host);
        c.reply.bulk(std::to_string(replica.port));
        c.reply.bulk(std::to_string(replica.confirmed));
    }
}

constexpr CommandSpec kSpecs[] = {
    {"replicaof", 3, kAdmin | kNotInMulti, replicaof, "<host port|NO ONE>",
     "Makes this server a copy of another one, or a primary again"},
    {"slaveof", 3, kAdmin | kNotInMulti, replicaof, "<host port|NO ONE>", "The old name of REPLICAOF"},
    {"role", 1, kRead, role, "", "Whether this server is a primary or a replica"},
    {"psync", -3, kAdmin | kNotInMulti, psync, "replicationid offset",
     "Sent by replicas: asks for the changes"},
    {"replconf", -1, kAdmin | kNotInMulti, replconf, "[option value [option value ...]]", "Sent by replicas"},
};

}  // namespace

std::span<const CommandSpec> replicationCommands() { return kSpecs; }

}  // namespace mr
