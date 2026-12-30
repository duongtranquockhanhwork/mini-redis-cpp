#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "net/resp.hpp"
#include "util/buffer.hpp"

namespace mr {

struct CommandSpec;

using StringSet = std::set<std::string, std::less<>>;

// Commands collected between MULTI and EXEC.
struct Transaction {
    std::vector<std::vector<std::string>> commands;
    unsigned flags = 0;   // of all collected commands together
    bool broken = false;  // one was refused, so EXEC has to refuse all
};

// A command that found nothing yet, such as BLPOP on an empty list. It runs
// again whenever one of the keys changes, until it succeeds or times out.
struct BlockedCommand {
    const CommandSpec* command = nullptr;
    std::vector<std::string> args;
    std::vector<std::string> keys;
    std::int64_t deadline = 0;  // unix milliseconds, 0 for never
};

// What the command layer knows about a client. The network layer derives from
// this; tests and log replay use it directly.
struct Session {
    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    virtual ~Session() = default;

    // Called when something was written to `out` outside the client's own
    // command: a published message, or the reply to a command that had to wait.
    virtual void onOutput() {}
    // Close the connection as soon as possible.
    virtual void disconnect() {}

    ReplyWriter reply() { return {out, resp3}; }
    // For everything that is not the reply to this client's own command. While
    // one is running, that has to wait: its reply may be half written.
    ReplyWriter message() { return {running ? afterReply : out, resp3}; }

    std::uint64_t id = 0;
    std::string name;
    std::string address;  // "ip:port"
    std::int64_t connectedAt = 0;
    std::int64_t lastActiveAt = 0;
    std::string_view lastCommand = "";

    Buffer out;
    Buffer afterReply;
    bool running = false;
    bool resp3 = false;
    bool authenticated = true;
    bool monitoring = false;
    bool isReplica = false;
    bool closeAfterReply = false;

    StringSet channels;
    StringSet patterns;
    std::size_t subscriptionCount() const { return channels.size() + patterns.size(); }

    std::optional<Transaction> transaction;

    StringSet watched;
    bool watchedKeyChanged = false;

    std::optional<BlockedCommand> blocked;
};

}  // namespace mr
