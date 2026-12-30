#include "core/waiting_room.hpp"

#include <algorithm>

namespace mr {
namespace {

std::int64_t deadlineOf(const Session& session) {
    return session.blocked->deadline == 0 ? INT64_MAX : session.blocked->deadline;
}

}  // namespace

void WaitingRoom::enter(Session& session) {
    for (const std::string& key : session.blocked->keys) byKey_.add(key, session);
    byDeadline_.emplace(deadlineOf(session), &session);
    ++count_;
}

void WaitingRoom::leave(Session& session) {
    if (!session.blocked) return;
    for (const std::string& key : session.blocked->keys) byKey_.remove(key, session);
    byDeadline_.erase({deadlineOf(session), &session});
    session.blocked.reset();
    --count_;
}

void WaitingRoom::keyChanged(std::string_view key) {
    if (byKey_.empty() || byKey_.find(key) == nullptr) return;
    if (std::find(changedKeys_.begin(), changedKeys_.end(), key) == changedKeys_.end()) {
        changedKeys_.emplace_back(key);
    }
}

std::optional<std::string> WaitingRoom::takeChangedKey() {
    if (changedKeys_.empty()) return std::nullopt;
    std::string key = std::move(changedKeys_.front());
    changedKeys_.pop_front();
    return key;
}

std::vector<Session*> WaitingRoom::waitingFor(std::string_view key) {
    const auto* sessions = byKey_.find(key);
    return sessions ? *sessions : std::vector<Session*>{};
}

std::optional<std::int64_t> WaitingRoom::nextDeadline() const {
    if (byDeadline_.empty() || byDeadline_.begin()->first == INT64_MAX) return std::nullopt;
    return byDeadline_.begin()->first;
}

Session* WaitingRoom::takeTimedOut(std::int64_t now) {
    const auto deadline = nextDeadline();
    return deadline && *deadline <= now ? byDeadline_.begin()->second : nullptr;
}

std::vector<Session*> WaitingRoom::everyone() const {
    std::vector<Session*> all;
    for (const auto& [deadline, session] : byDeadline_) all.push_back(session);
    return all;
}

}  // namespace mr
