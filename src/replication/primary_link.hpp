#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "core/engine.hpp"
#include "net/resp.hpp"
#include "util/unique_fd.hpp"

namespace mr {

class Replication;

// The replica's side: connects to the primary, copies its dataset and then
// applies its changes as they arrive. Reconnects by itself.
class PrimaryLink {
public:
    enum class State { Waiting, Connecting, Handshake, Copying, Following };

    PrimaryLink(Replication& owner, Engine& engine, std::string host, std::uint16_t port)
        : replication_(owner), engine_(engine), host_(std::move(host)), port_(port) {}

    const std::string& host() const { return host_; }
    std::uint16_t port() const { return port_; }
    State state() const { return state_; }
    std::int64_t secondsSinceContact(std::int64_t now) const { return (now - lastContact_) / 1000; }

    // For epoll. The number tells one connection from the next, because both
    // may well have the same descriptor.
    int fd() const { return socket_.get(); }
    std::uint32_t interest() const;
    std::uint64_t connectionNumber() const { return connection_; }
    void onEvent(std::uint32_t events);

    // To be called about ten times per second.
    void tick();

private:
    void connect();
    void lost(const std::string& why, std::int64_t retryAfter = 0);
    void introduce();
    void read();
    // Each takes what it can use from in_ and returns false if it needs more.
    bool handleReply();
    bool handleSnapshot();
    bool handleChanges();
    bool apply(Args args);  // false after an error
    void send(Args args);
    void flush();

    Replication& replication_;
    Engine& engine_;
    std::string host_;
    std::uint16_t port_;

    State state_ = State::Waiting;
    UniqueFd socket_;
    bool broken_ = false;  // to be closed by the next tick
    std::uint64_t connection_ = 0;
    std::int64_t nextAttempt_ = 0;
    std::int64_t lastContact_ = 0;
    std::int64_t lastReport_ = 0;

    int repliesBeforeSync_ = 0;
    std::string copyId_;  // the state that the snapshot being copied stands for
    std::uint64_t copyOffset_ = 0;
    std::optional<std::uint64_t> snapshotLeft_;  // empty until its length is known
    Buffer in_;
    Buffer out_;
    RespParser parser_{/*allowInline=*/false};
    std::optional<LogReader> reader_;
    Buffer uncommitted_;  // raw bytes of a transaction that is still arriving
};

}  // namespace mr
