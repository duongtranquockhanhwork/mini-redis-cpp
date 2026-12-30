#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "core/session_index.hpp"

namespace mr {

// Clients whose command has to wait for a key: BLPOP and its relatives.
class WaitingRoom {
public:
    std::size_t size() const { return count_; }

    // session.blocked describes what it waits for.
    void enter(Session& session);
    void leave(Session& session);

    // Remembers the key if somebody waits for it. The waiting commands cannot
    // run right away: another command is still in the middle of its work.
    void keyChanged(std::string_view key);
    std::optional<std::string> takeChangedKey();
    // Longest waiting first.
    std::vector<Session*> waitingFor(std::string_view key);

    std::optional<std::int64_t> nextDeadline() const;
    Session* takeTimedOut(std::int64_t now);
    std::vector<Session*> everyone() const;

private:
    SessionIndex byKey_;
    std::set<std::pair<std::int64_t, Session*>> byDeadline_;  // includes those without one, as INT64_MAX
    std::deque<std::string> changedKeys_;
    std::size_t count_ = 0;
};

}  // namespace mr
