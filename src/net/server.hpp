#pragma once

#include <sys/epoll.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "core/engine.hpp"
#include "core/session.hpp"
#include "net/resp.hpp"
#include "util/unique_fd.hpp"

namespace mr {

class Server;

struct Client final : Session {
    Client(Server& owner, UniqueFd socket) : server(owner), fd(std::move(socket)) {}
    void onOutput() override;
    void disconnect() override;

    Server& server;
    UniqueFd fd;
    RespParser parser;
    std::uint32_t interest = 0;  // events registered with epoll
    bool queued = false;         // is in Server::ready_
    bool paused = false;         // not reading: too much unsent output, or blocked in BLPOP
    bool dead = false;           // freed at the end of the loop round
};

// One thread, one epoll instance, level-triggered, all sockets non-blocking.
//
// Each round: wait, read and execute, flush the AOF once, then send replies.
// Flushing between executing and replying is what makes an acknowledged write
// a logged write, and one flush covers every client of the round.
class Server {
public:
    explicit Server(Engine& engine) : engine_(engine) {}

    // Returns an error message, empty on success.
    std::string listen();
    // Runs until SIGINT, SIGTERM or SHUTDOWN. Returns the exit code.
    int run();

private:
    friend struct Client;

    // Above this much unsent output a client's commands wait in its input.
    static constexpr std::size_t kPauseOutput = 1024 * 1024;
    // Subscribers cannot be paused (others publish), so a slow one is dropped.
    static constexpr std::size_t kMaxPushedOutput = 32 * 1024 * 1024;

    int waitTimeout() const;
    void acceptClients();
    void readFrom(Client& client);
    void executeInput(Client& client);
    void sendTo(Client& client);
    void sendReplies();
    void housekeeping();
    void enqueue(Client& client);
    void updateInterest(Client& client);
    void watchPrimaryLink();
    void kill(Client& client);
    void freeDeadClients();

    Engine& engine_;
    UniqueFd listener_;
    UniqueFd epoll_;
    UniqueFd signals_;
    std::vector<std::unique_ptr<Client>> clients_;  // indexed by fd
    std::vector<Client*> ready_;                    // have output or paused input to process
    std::vector<int> dead_;
    std::uint64_t nextId_ = 1;
    std::uint64_t linkNumber_ = 0;  // of the connection to a primary that epoll knows
    std::uint32_t linkInterest_ = 0;
    std::array<epoll_event, 256> events_{};
};

}  // namespace mr
