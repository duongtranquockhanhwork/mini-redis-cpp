#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "core/engine.hpp"
#include "persistence/background_snapshot.hpp"
#include "replication/change_stream.hpp"
#include "replication/primary_link.hpp"

namespace mr {

// Keeps copies of the dataset on other servers. Asynchronous: a client gets its
// answer before the replicas have the change, so a primary that dies can take
// the last few changes with it.
//
// A server can have replicas and be one at the same time. It then passes on
// what it receives unchanged.
class Replication {
public:
    static constexpr std::int64_t kPingMillis = 10'000;
    static constexpr std::int64_t kTimeoutMillis = 60'000;

    explicit Replication(Engine& engine)
        : engine_(engine), snapshot_("replica-" + std::to_string(engine.config().port) + ".tmp") {}

    void tick();
    bool needsTick() const { return link_ || !replicas_.empty(); }
    ChangeStream& stream() { return stream_; }
    const ChangeStream& stream() const { return stream_; }
    std::size_t memory() const;

    // As a primary
    enum class Stage {
        Queued,     // needs a copy of the dataset
        Preparing,  // the snapshot for it is being written
        Copying,    // the snapshot is on its way
        Following,
    };
    struct Replica {
        Stage stage = Stage::Queued;
        std::string host;
        std::uint16_t port = 0;
        UniqueFd file;                // what is left of the snapshot
        Buffer pending;               // changes that have to wait for it
        std::uint64_t confirmed = 0;  // the replica has everything before this
        std::int64_t lastSeen = 0;

        std::string address() const { return host + ":" + std::to_string(port); }
    };
    const std::map<Session*, Replica>& replicas() const { return replicas_; }
    void announcePort(Session& session, std::uint16_t port) { announcedPorts_[&session] = port; }
    void addReplica(Session& session, std::string_view id, std::uint64_t offset);
    void confirm(Session& session, std::uint64_t offset);
    void remove(Session& session);
    // Everything written so far has been sent: add the next piece of a copy.
    void continueCopy(Session& session);

    // Whether anybody needs to know the changes that are made here.
    bool recording() const { return recording_ && !link_; }
    void append(std::string_view encodedCommands);

    // As a replica
    void follow(std::string host, std::uint16_t port);
    void stopFollowing();
    const PrimaryLink* link() const { return link_.get(); }
    PrimaryLink* link() { return link_.get(); }
    // Until the first copy is complete there is nothing sensible to read.
    bool hasDataset() const { return hasDataset_; }

    // Called by PrimaryLink
    std::uint64_t nextConnectionNumber() { return ++connections_; }
    void beginCopy();
    void finishCopy(std::string_view id, std::uint64_t offset);
    void persist(std::string_view encodedCommands);
    void pass(std::string_view bytes) { append(bytes); }

private:
    void startSnapshot();
    void finishSnapshot();

    Engine& engine_;
    ChangeStream stream_;
    bool recording_ = false;  // from the first replica on

    std::map<Session*, Replica> replicas_;
    std::map<Session*, std::uint16_t> announcedPorts_;
    BackgroundSnapshot snapshot_;
    std::int64_t lastPing_ = 0;

    std::unique_ptr<PrimaryLink> link_;
    std::uint64_t connections_ = 0;
    bool hasDataset_ = true;
};

}  // namespace mr
