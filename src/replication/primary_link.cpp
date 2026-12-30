#include "replication/primary_link.hpp"

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "replication/replication.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

namespace mr {
namespace {

constexpr std::int64_t kRetryMillis = 1'000;
constexpr std::int64_t kSlowRetryMillis = 10'000;  // when it is unlikely to work
constexpr std::int64_t kReportMillis = 1'000;

// While the changes of a primary are applied, nothing expires by itself: the
// primary sends a DEL for every key that does.
class IgnoreExpiry {
public:
    explicit IgnoreExpiry(Keyspace& db) : db_(db), before_(db.expiryMode()) {
        db_.setExpiryMode(ExpiryMode::Ignore);
    }
    ~IgnoreExpiry() { db_.setExpiryMode(before_); }
    IgnoreExpiry(const IgnoreExpiry&) = delete;
    IgnoreExpiry& operator=(const IgnoreExpiry&) = delete;

private:
    Keyspace& db_;
    ExpiryMode before_;
};

std::string_view word(std::string_view line, std::size_t index) {
    for (; index > 0 && !line.empty(); --index) {
        line.remove_prefix(std::min(line.find(' '), line.size() - 1) + 1);
    }
    return line.substr(0, line.find(' '));
}

}  // namespace

void PrimaryLink::connect() {
    nextAttempt_ = engine_.db().now() + kRetryMillis;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    // Looking up a name blocks, but it is only done while there is no primary.
    if (::getaddrinfo(host_.c_str(), std::to_string(port_).c_str(), &hints, &found) != 0) {
        nextAttempt_ += kSlowRetryMillis;
        return logLine("replication: cannot find the address of " + host_);
    }
    socket_ = UniqueFd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    const int on = 1;
    ::setsockopt(socket_.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    const int result = ::connect(socket_.get(), found->ai_addr, found->ai_addrlen);
    ::freeaddrinfo(found);
    if (result != 0 && errno != EINPROGRESS) {
        logLine(std::string("replication: cannot connect: ") + std::strerror(errno));
        return socket_.reset();
    }
    connection_ = replication_.nextConnectionNumber();
    state_ = State::Connecting;
    lastContact_ = engine_.db().now();
}

void PrimaryLink::lost(const std::string& why, std::int64_t retryAfter) {
    if (broken_) return;
    logLine("replication: lost the primary: " + why);
    // The descriptor stays open until the end of the event loop round, so that
    // its number cannot be given to a new client in the meantime.
    broken_ = true;
    nextAttempt_ = engine_.db().now() + (retryAfter > 0 ? retryAfter : kRetryMillis);
}

std::uint32_t PrimaryLink::interest() const {
    if (state_ == State::Connecting) return EPOLLOUT;
    return EPOLLIN | (out_.empty() ? 0U : static_cast<std::uint32_t>(EPOLLOUT));
}

void PrimaryLink::onEvent(std::uint32_t events) {
    if (broken_) return;
    if (state_ == State::Connecting) {
        int error = 0;
        socklen_t size = sizeof error;
        ::getsockopt(socket_.get(), SOL_SOCKET, SO_ERROR, &error, &size);
        if (error != 0) return lost(std::strerror(error));
        introduce();
    }
    if (events & EPOLLOUT) flush();
    if (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) read();
}

void PrimaryLink::introduce() {
    state_ = State::Handshake;
    in_.clear();
    out_.clear();
    const Config& config = engine_.config();
    repliesBeforeSync_ = 1;
    if (!config.primaryPassword.empty()) {
        const std::string_view auth[] = {"AUTH", config.primaryPassword};
        send(auth);
        ++repliesBeforeSync_;
    }
    const std::string port = std::to_string(config.port);
    const std::string_view configure[] = {"REPLCONF", "listening-port", port};
    send(configure);
    const ChangeStream& stream = replication_.stream();
    const std::string offset = std::to_string(stream.offset());
    const std::string_view sync[] = {"PSYNC", stream.id(), offset};
    send(sync);
}

void PrimaryLink::tick() {
    const std::int64_t now = engine_.db().now();
    if (broken_) {
        broken_ = false;
        socket_.reset();
        state_ = State::Waiting;
    }
    if (state_ == State::Waiting) {
        if (now >= nextAttempt_) connect();
        return;
    }
    if (now - lastContact_ > Replication::kTimeoutMillis) return lost("nothing heard from it for a minute");
    if (state_ == State::Following && now - lastReport_ >= kReportMillis) {
        lastReport_ = now;
        const std::string offset = std::to_string(replication_.stream().offset());
        const std::string_view report[] = {"REPLCONF", "ACK", offset};
        send(report);
    }
}

void PrimaryLink::send(Args args) {
    encodeCommand(out_, args);
    flush();
}

void PrimaryLink::flush() {
    while (!out_.empty()) {
        const ssize_t n = ::send(socket_.get(), out_.data(), out_.size(), MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return;
        if (n < 0) return lost(std::strerror(errno));
        out_.consume(static_cast<std::size_t>(n));
    }
}

void PrimaryLink::read() {
    // One read per round, so that clients are served even during a large copy.
    constexpr std::size_t kReadSize = 128 * 1024;
    const ssize_t n = ::read(socket_.get(), in_.prepare(kReadSize), kReadSize);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n < 0) return lost(std::strerror(errno));
    if (n == 0) return lost("connection closed");
    in_.commit(static_cast<std::size_t>(n));
    engine_.stats().bytesReceived += static_cast<std::uint64_t>(n);
    lastContact_ = engine_.db().now();

    for (bool more = true; more && !broken_;) {
        more = state_ == State::Handshake ? handleReply()
               : state_ == State::Copying ? handleSnapshot()
                                          : handleChanges();
    }
}

bool PrimaryLink::handleReply() {
    // While the primary prepares a snapshot, it sends empty lines to show that
    // it is alive.
    while (!in_.empty() && *in_.data() == '\n') in_.consume(1);
    const std::size_t end = in_.view().find("\r\n");
    if (end == std::string_view::npos) return false;
    const std::string line(in_.view().substr(0, end));
    in_.consume(end + 2);
    if (line.starts_with('-')) {
        lost("it answers \"" + line.substr(1) + "\"", kSlowRetryMillis);
        return false;
    }
    if (repliesBeforeSync_ > 0) {
        --repliesBeforeSync_;
        return true;
    }

    parser_ = RespParser(/*allowInline=*/false);
    reader_.emplace(engine_);
    uncommitted_.clear();
    lastReport_ = 0;
    if (word(line, 0) == "+CONTINUE") {
        replication_.stream().rename(word(line, 1));
        state_ = State::Following;
        logLine("replication: continuing where the connection broke");
        return true;
    }
    const auto offset = parseInt(word(line, 2));
    if (word(line, 0) != "+FULLRESYNC" || !offset || *offset < 0) {
        lost("it answers \"" + line + "\"", kSlowRetryMillis);
        return false;
    }
    copyId_ = word(line, 1);
    copyOffset_ = static_cast<std::uint64_t>(*offset);
    snapshotLeft_.reset();
    state_ = State::Copying;
    logLine("replication: copying the whole dataset");
    replication_.beginCopy();
    return true;
}

bool PrimaryLink::handleSnapshot() {
    if (!snapshotLeft_) {
        while (!in_.empty() && *in_.data() == '\n') in_.consume(1);
        const std::size_t end = in_.view().find("\r\n");
        if (end == std::string_view::npos) return false;
        const std::string_view header = in_.view().substr(0, end);
        const auto length = header.starts_with('$') ? parseInt(header.substr(1)) : std::nullopt;
        if (!length || *length < 0) {
            lost("no snapshot where one was expected", kSlowRetryMillis);
            return false;
        }
        in_.consume(end + 2);
        snapshotLeft_ = static_cast<std::uint64_t>(*length);
    }

    const std::size_t taken = std::min<std::uint64_t>(in_.size(), *snapshotLeft_);
    parser_.input().append(in_.view().substr(0, taken));
    in_.consume(taken);
    *snapshotLeft_ -= taken;
    const IgnoreExpiry guard(engine_.db());
    RespParser::Status status;
    while ((status = parser_.next()) == RespParser::Status::Ready) {
        if (!apply(parser_.args())) return false;
        replication_.persist(parser_.raw());
    }
    if (status == RespParser::Status::NeedMore && *snapshotLeft_ > 0) return false;
    if (status == RespParser::Status::Error || !parser_.input().empty()) {
        lost("cannot read its snapshot. Only another mini-redis can be the primary", kSlowRetryMillis);
        return false;
    }
    replication_.finishCopy(copyId_, copyOffset_);
    state_ = State::Following;
    logLine("replication: copy complete, " + std::to_string(engine_.db().size()) + " keys");
    return true;
}

bool PrimaryLink::handleChanges() {
    parser_.input().append(in_.view());
    in_.clear();
    const IgnoreExpiry guard(engine_.db());
    RespParser::Status status;
    while ((status = parser_.next()) == RespParser::Status::Ready) {
        const Args args = parser_.args();
        uncommitted_.append(parser_.raw());
        if (args[0] == "PING") {
            replication_.pass(uncommitted_.view());
        } else if (args[0] == "PUBLISH" && args.size() == 3) {
            engine_.pubsub().publish(args[1], args[2]);
            replication_.pass(uncommitted_.view());
        } else {
            if (!apply(args)) return false;
            // The position only moves on once a transaction is complete. If the
            // connection breaks in the middle, all of it is sent again.
            if (reader_->insideTransaction()) continue;
            replication_.persist(uncommitted_.view());
            replication_.pass(uncommitted_.view());
        }
        uncommitted_.clear();
    }
    if (status == RespParser::Status::Error) lost(parser_.error());
    return false;
}

bool PrimaryLink::apply(Args args) {
    const std::string error = reader_->apply(args);
    if (error.empty()) return true;
    // The two datasets differ, which must not happen. Start over with a copy.
    replication_.stream().forget();
    lost("cannot apply a change (" + error + "), starting over");
    return false;
}

}  // namespace mr
