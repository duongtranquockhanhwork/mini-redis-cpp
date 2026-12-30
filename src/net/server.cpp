#include "net/server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>

#include "net/status_page.hpp"
#include "persistence/aof.hpp"
#include "replication/replication.hpp"
#include "util/log.hpp"

namespace mr {
namespace {

std::string systemError(const std::string& what) { return what + ": " + std::strerror(errno); }

// Makes room for the configured number of clients, or lowers that number to
// what the OS allows, so accept() does not run into EMFILE later.
std::size_t limitClients(std::size_t wanted) {
    constexpr rlim_t kReserved = 32;  // log file, epoll, signals, ...
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) return wanted;
    const rlim_t needed = wanted + kReserved;
    if (limit.rlim_cur < needed) {
        limit.rlim_cur = std::min<rlim_t>(needed, limit.rlim_max);
        ::setrlimit(RLIMIT_NOFILE, &limit);
        ::getrlimit(RLIMIT_NOFILE, &limit);
    }
    if (limit.rlim_cur <= kReserved) return 1;
    return std::min<std::size_t>(wanted, limit.rlim_cur - kReserved);
}

std::string describe(const sockaddr_in& address) {
    char ip[INET_ADDRSTRLEN] = "";
    ::inet_ntop(AF_INET, &address.sin_addr, ip, sizeof ip);
    return std::string(ip) + ":" + std::to_string(ntohs(address.sin_port));
}

void configureSocket(int fd) {
    const auto set = [fd](int level, int option, int value) {
        ::setsockopt(fd, level, option, &value, sizeof value);
    };
    set(IPPROTO_TCP, TCP_NODELAY, 1);
    // Notices within ten minutes when the other machine has disappeared.
    set(SOL_SOCKET, SO_KEEPALIVE, 1);
    set(IPPROTO_TCP, TCP_KEEPIDLE, 300);
    set(IPPROTO_TCP, TCP_KEEPINTVL, 100);
    set(IPPROTO_TCP, TCP_KEEPCNT, 3);
}

}  // namespace

void Client::onOutput() {
    if (dead) return;
    const bool listening = monitoring || subscriptionCount() > 0;
    if (listening && out.size() > Server::kMaxPushedOutput) {
        logLine("client " + std::to_string(id) + " reads too slowly, disconnecting");
        server.kill(*this);
        return;
    }
    server.enqueue(*this);
}

void Client::disconnect() { server.kill(*this); }

std::string Server::listen() {
    Config& config = engine_.config();
    config.maxClients = limitClients(config.maxClients);

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(config.port);
    if (::inet_pton(AF_INET, config.bind.c_str(), &address.sin_addr) != 1) {
        return "bind: '" + config.bind + "' is not an IPv4 address";
    }
    listener_ = UniqueFd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!listener_) return systemError("socket");
    const int on = 1;
    ::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    // If the previous server was killed just after forking for an AOF rewrite,
    // its child may hold the port for another moment.
    int attempts = 10;
    while (::bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
        if (errno != EADDRINUSE || --attempts == 0) {
            return systemError("bind " + config.bind + ":" + std::to_string(config.port));
        }
        ::usleep(20'000);
    }

    epoll_ = UniqueFd(::epoll_create1(EPOLL_CLOEXEC));
    if (!epoll_) return systemError("epoll_create1");

    // Signals arrive as ordinary readable events, so there is no handler that
    // could interrupt the program at an awkward point.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    ::pthread_sigmask(SIG_BLOCK, &mask, nullptr);
    signals_ = UniqueFd(::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC));
    if (!signals_) return systemError("signalfd");

    for (const int fd : {listener_.get(), signals_.get()}) {
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.fd = fd;
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, fd, &event) != 0) return systemError("epoll_ctl");
    }
    return {};
}

int Server::run() {
    // Only now: until the AOF is loaded, clients should get "refused".
    if (::listen(listener_.get(), 511) != 0) {
        logLine(systemError("listen"));
        return 1;
    }
    logLine("ready to accept connections on " + engine_.config().bind + ":" +
            std::to_string(engine_.config().port));

    while (!engine_.shutdownRequested) {
        watchPrimaryLink();
        const int count =
            ::epoll_wait(epoll_.get(), events_.data(), static_cast<int>(events_.size()), waitTimeout());
        if (count < 0 && errno != EINTR) {
            logLine(systemError("epoll_wait"));
            return 1;
        }
        engine_.syncClock();
        PrimaryLink* const link = engine_.replication() ? engine_.replication()->link() : nullptr;
        const int linkFd = link ? link->fd() : -1;
        for (int i = 0; i < count; ++i) {
            const epoll_event& event = events_[static_cast<std::size_t>(i)];
            const int fd = event.data.fd;
            if (fd == listener_.get()) {
                acceptClients();
            } else if (fd == signals_.get()) {
                logLine("signal received, shutting down");
                engine_.shutdownRequested = true;
            } else if (fd == linkFd) {
                // A command earlier in this round may have replaced the link.
                if (engine_.replication()->link() == link) link->onEvent(event.events);
            } else {
                // Clients are only freed at the end of the round, so this fd
                // cannot have been reused by another client in the meantime.
                Client& client = *clients_[static_cast<std::size_t>(fd)];
                if (client.dead) continue;
                if (event.events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
                    kill(client);
                    continue;
                }
                if (event.events & EPOLLIN) readFrom(client);
                if (event.events & EPOLLOUT) enqueue(client);
            }
        }
        housekeeping();
        if (engine_.aof() && !engine_.aof()->flush()) {
            logLine("cannot honour appendfsync always, exiting without acknowledging");
            return 1;
        }
        sendReplies();
        freeDeadClients();
    }

    if (engine_.aof() && !engine_.aof()->close()) {
        logLine("final AOF flush failed: " + engine_.aof()->lastError());
        return 1;
    }
    logLine("bye");
    return 0;
}

// Sleeps exactly until there is something to do: with nothing pending and no
// TTLs the process uses no CPU at all.
int Server::waitTimeout() const {
    if (!ready_.empty()) return 0;
    std::int64_t timeout = std::min<std::int64_t>(engine_.idleMillis().value_or(-1), 60'000);
    if ((engine_.aof() && engine_.aof()->needsTick()) ||
        (engine_.replication() && engine_.replication()->needsTick())) {
        timeout = timeout < 0 ? 100 : std::min<std::int64_t>(timeout, 100);
    }
    return static_cast<int>(timeout);
}

void Server::housekeeping() {
    engine_.housekeeping();
    if (engine_.aof()) engine_.aof()->tick(engine_.db());
    if (engine_.replication()) engine_.replication()->tick();
}

// The link comes and goes on its own schedule, so epoll is brought up to date
// before every wait. A closed socket leaves epoll by itself.
void Server::watchPrimaryLink() {
    PrimaryLink* link = engine_.replication() ? engine_.replication()->link() : nullptr;
    if (link == nullptr || link->fd() < 0) {
        linkNumber_ = 0;
        return;
    }
    const bool isNew = linkNumber_ != link->connectionNumber();
    if (!isNew && linkInterest_ == link->interest()) return;
    linkNumber_ = link->connectionNumber();
    linkInterest_ = link->interest();
    epoll_event event{};
    event.events = linkInterest_;
    event.data.fd = link->fd();
    ::epoll_ctl(epoll_.get(), isNew ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, link->fd(), &event);
}

void Server::acceptClients() {
    for (;;) {
        sockaddr_in address{};
        socklen_t length = sizeof address;
        UniqueFd socket(::accept4(listener_.get(), reinterpret_cast<sockaddr*>(&address), &length,
                                  SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (!socket) {
            if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) logLine(systemError("accept"));
            return;
        }
        ++engine_.stats().totalConnections;
        if (engine_.sessions().size() >= engine_.config().maxClients) {
            constexpr std::string_view kFull = "-ERR max number of clients reached\r\n";
            [[maybe_unused]] const ssize_t n = ::send(socket.get(), kFull.data(), kFull.size(), MSG_NOSIGNAL);
            continue;
        }
        configureSocket(socket.get());

        const int fd = socket.get();
        auto client = std::make_unique<Client>(*this, std::move(socket));
        client->id = nextId_++;
        client->address = describe(address);
        client->interest = EPOLLIN;
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.fd = fd;
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, fd, &event) != 0) continue;
        const auto slot = static_cast<std::size_t>(fd);
        if (clients_.size() <= slot) clients_.resize(slot + 1);
        clients_[slot] = std::move(client);
        engine_.open(*clients_[slot]);
    }
}

void Server::readFrom(Client& client) {
    // One read per round keeps a client that streams data from starving the
    // others; epoll reports the rest next time.
    constexpr std::size_t kReadSize = 16 * 1024;
    Buffer& input = client.parser.input();
    char* space = input.prepare(kReadSize);
    const ssize_t n = ::read(client.fd.get(), space, input.writable());
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR) kill(client);
        return;
    }
    if (n == 0) {
        // The peer may have closed only its sending side and still be waiting
        // for replies, so deliver what is left before closing.
        client.closeAfterReply = true;
        enqueue(client);
        return;
    }
    input.commit(static_cast<std::size_t>(n));
    engine_.stats().bytesReceived += static_cast<std::uint64_t>(n);
    executeInput(client);
}

void Server::executeInput(Client& client) {
    client.paused = false;
    engine_.refreshClock();
    while (!client.closeAfterReply && !client.dead) {
        // Not so for a replica: its reports show that it is still there, however
        // far behind it is.
        if (client.blocked || (client.out.size() > kPauseOutput && !client.isReplica)) {
            client.paused = true;
            break;
        }
        client.parser.allowLarge(client.authenticated);
        const RespParser::Status status = client.parser.next();
        if (status == RespParser::Status::NeedMore) break;
        if (status == RespParser::Status::Http) {
            if (const auto answer = answerHttp(engine_, client.parser.input().view())) {
                client.out.append(*answer);
                client.closeAfterReply = true;
            }
            break;
        }
        if (status == RespParser::Status::Error) {
            client.reply().error("ERR " + client.parser.error());
            client.closeAfterReply = true;
            break;
        }
        engine_.execute(client, client.parser.args());
    }
    enqueue(client);
}

void Server::enqueue(Client& client) {
    if (client.queued || client.dead) return;
    client.queued = true;
    ready_.push_back(&client);
}

void Server::sendReplies() {
    // Clients resumed below execute more commands. Their replies have to wait
    // for the next round's AOF flush, hence the swap.
    std::vector<Client*> ready;
    ready.swap(ready_);
    for (Client* client : ready) {
        client->queued = false;
        if (!client->dead) sendTo(*client);
    }
}

void Server::sendTo(Client& client) {
    while (!client.out.empty()) {
        const ssize_t n = ::send(client.fd.get(), client.out.data(), client.out.size(), MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n < 0) return kill(client);
        client.out.consume(static_cast<std::size_t>(n));
        engine_.stats().bytesSent += static_cast<std::uint64_t>(n);
    }
    if (client.out.empty()) {
        if (client.closeAfterReply) return kill(client);
        if (client.paused && !client.blocked) executeInput(client);
        if (client.isReplica) engine_.replication()->continueCopy(client);
    }
    updateInterest(client);
}

void Server::updateInterest(Client& client) {
    std::uint32_t wanted = 0;
    if (!client.paused && !client.closeAfterReply) wanted |= EPOLLIN;
    if (!client.out.empty()) wanted |= EPOLLOUT;
    // Nothing is read from a blocked client, so ask to be told if it leaves.
    if (client.blocked) wanted |= EPOLLRDHUP;
    if (wanted == client.interest) return;
    epoll_event event{};
    event.events = wanted;
    event.data.fd = client.fd.get();
    if (::epoll_ctl(epoll_.get(), EPOLL_CTL_MOD, client.fd.get(), &event) != 0) return kill(client);
    client.interest = wanted;
}

// Only marks the client: the caller may be in the middle of using it, or of
// iterating over the subscribers it belongs to.
void Server::kill(Client& client) {
    if (client.dead) return;
    client.dead = true;
    engine_.stopWaiting(client);
    dead_.push_back(client.fd.get());
}

void Server::freeDeadClients() {
    for (const int fd : dead_) {
        std::unique_ptr<Client>& slot = clients_[static_cast<std::size_t>(fd)];
        if (slot->queued) std::erase(ready_, slot.get());
        engine_.close(*slot);
        slot.reset();  // closes the socket, which also removes it from epoll
    }
    dead_.clear();
}

}  // namespace mr
