#include "replication/replication.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "persistence/aof.hpp"
#include "util/log.hpp"

namespace mr {

void Replication::addReplica(Session& session, std::string_view id, std::uint64_t offset) {
    recording_ = true;
    Replica& replica = replicas_[&session];
    replica.host = session.address.substr(0, session.address.find(':'));
    replica.port = announcedPorts_[&session];
    replica.lastSeen = engine_.db().now();
    session.isReplica = true;
    if (!hasDataset_ || !stream_.reachesBackTo(id, offset)) return;  // tick() will make a copy

    session.reply().simple("CONTINUE " + stream_.id());
    session.out.append(stream_.since(offset));
    replica.stage = Stage::Following;
    replica.confirmed = offset;
    logLine("replication: " + replica.address() + " continues where its connection broke");
}

void Replication::confirm(Session& session, std::uint64_t offset) {
    const auto found = replicas_.find(&session);
    if (found == replicas_.end()) return;
    found->second.confirmed = offset;
    found->second.lastSeen = engine_.db().now();
}

void Replication::remove(Session& session) {
    announcedPorts_.erase(&session);
    const auto found = replicas_.find(&session);
    if (found == replicas_.end()) return;
    logLine("replication: " + found->second.address() + " has left");
    replicas_.erase(found);
}

void Replication::append(std::string_view encodedCommands) {
    constexpr std::size_t kMaxWaiting = 256 * 1024 * 1024;
    stream_.append(encodedCommands, engine_.config().replicationBacklog);
    for (auto& [session, replica] : replicas_) {
        if (replica.stage == Stage::Queued) continue;
        const bool following = replica.stage == Stage::Following;
        Buffer& target = following ? session->out : replica.pending;
        target.append(encodedCommands);
        if (target.size() > kMaxWaiting) {
            logLine("replication: " + replica.address() + " is too slow, disconnecting");
            session->disconnect();
            target = Buffer{};
        } else if (following) {
            session->onOutput();
        }
    }
}

void Replication::tick() {
    if (link_) link_->tick();
    if (snapshot_.running()) finishSnapshot();
    if (!snapshot_.running() && hasDataset_) startSnapshot();
    if (replicas_.empty()) return;

    const std::int64_t now = engine_.db().now();
    for (auto& [session, replica] : replicas_) {
        if (replica.stage != Stage::Following) replica.lastSeen = now;  // busy copying
        if (now - replica.lastSeen > kTimeoutMillis) session->disconnect();
    }
    if (now - lastPing_ < kPingMillis) return;
    lastPing_ = now;
    // A server that is a replica itself passes on the pings of its primary. Its
    // own would make the two streams differ.
    if (!link_) append("*1\r\n$4\r\nPING\r\n");
    for (auto& [session, replica] : replicas_) {
        if (replica.stage != Stage::Queued && replica.stage != Stage::Preparing) continue;
        session->out.append("\n");
        session->onOutput();
    }
}

void Replication::startSnapshot() {
    for (auto& [session, replica] : replicas_) {
        if (replica.stage != Stage::Queued) continue;
        // One snapshot does for all that are waiting.
        if (!snapshot_.running() && !snapshot_.start(engine_.db()))
            return logLine("replication: cannot fork");
        replica.stage = Stage::Preparing;
        session->reply().simple("FULLRESYNC " + stream_.id() + " " + std::to_string(stream_.offset()));
        session->onOutput();
        logLine("replication: copying the dataset to " + replica.address());
    }
}

void Replication::finishSnapshot() {
    const auto status = snapshot_.poll();
    if (status == BackgroundSnapshot::Status::Running) return;
    for (auto& [session, replica] : replicas_) {
        if (replica.stage != Stage::Preparing) continue;
        replica.file = UniqueFd(::open(snapshot_.path().c_str(), O_RDONLY | O_CLOEXEC));
        struct stat info {};
        if (status == BackgroundSnapshot::Status::Failed || !replica.file ||
            ::fstat(replica.file.get(), &info) != 0) {
            logLine("replication: cannot write " + snapshot_.path());
            session->disconnect();
            continue;
        }
        replica.stage = Stage::Copying;
        session->out.append("$" + std::to_string(info.st_size) + "\r\n");
        session->onOutput();
    }
    ::unlink(snapshot_.path().c_str());  // the descriptors keep it alive until it is sent
}

void Replication::continueCopy(Session& session) {
    const auto found = replicas_.find(&session);
    if (found == replicas_.end() || found->second.stage != Stage::Copying) return;
    Replica& replica = found->second;
    constexpr std::size_t kPiece = 256 * 1024;
    const ssize_t n = ::read(replica.file.get(), session.out.prepare(kPiece), kPiece);
    if (n < 0) return session.disconnect();
    session.out.commit(static_cast<std::size_t>(n));
    if (n == 0) {
        session.out.append(replica.pending.view());
        replica.pending = Buffer{};
        replica.file.reset();
        replica.stage = Stage::Following;
        logLine("replication: " + replica.address() + " has a full copy");
    }
    session.onOutput();
}

void Replication::follow(std::string host, std::uint16_t port) {
    if (link_ && link_->host() == host && link_->port() == port) return;
    logLine("replication: following " + host + ":" + std::to_string(port));
    recording_ = true;  // others may want to follow this one
    link_ = std::make_unique<PrimaryLink>(*this, engine_, std::move(host), port);
    engine_.db().setExpiryMode(ExpiryMode::Hide);
    engine_.unblockAll("UNBLOCKED this server has become a replica");
}

void Replication::stopFollowing() {
    if (!link_) return;
    logLine("replication: this server is a primary now");
    link_.reset();
    stream_.branchOff();
    hasDataset_ = true;
    engine_.db().setExpiryMode(ExpiryMode::Remove);
}

void Replication::beginCopy() {
    hasDataset_ = false;
    stream_.forget();
    // The replicas of this server have to start over as well.
    for (auto& [session, replica] : replicas_) session->disconnect();
    engine_.allKeysWillGo();
    engine_.db().clear();
    persist("*1\r\n$8\r\nFLUSHALL\r\n");
}

void Replication::finishCopy(std::string_view id, std::uint64_t offset) {
    hasDataset_ = true;
    stream_.adopt(id, offset);
}

void Replication::persist(std::string_view encodedCommands) {
    if (Aof* aof = engine_.aof()) aof->append(encodedCommands);
}

std::size_t Replication::memory() const {
    std::size_t total = stream_.memory();
    for (const auto& [session, replica] : replicas_) {
        total += replica.pending.capacity() + session->out.capacity();
    }
    return total;
}

}  // namespace mr
