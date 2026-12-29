#include "core/pubsub.hpp"

#include "net/resp.hpp"
#include "util/strings.hpp"

namespace mr {
namespace {

bool add(Dict<PubSub::Subscribers>& index, std::set<std::string, std::less<>>& own, Session& session,
         std::string_view name) {
    if (!own.emplace(name).second) return false;
    index.findOrInsert(name).first->value.insert(&session);
    return true;
}

bool drop(Dict<PubSub::Subscribers>& index, std::set<std::string, std::less<>>& own, Session& session,
          std::string_view name) {
    const auto it = own.find(name);
    if (it == own.end()) return false;
    if (auto* entry = index.find(name)) {
        entry->value.erase(&session);
        if (entry->value.empty()) index.erase(name);
    }
    own.erase(it);
    return true;
}

}  // namespace

bool PubSub::subscribe(Session& s, std::string_view name) { return add(channels_, s.channels, s, name); }
bool PubSub::unsubscribe(Session& s, std::string_view name) { return drop(channels_, s.channels, s, name); }
bool PubSub::subscribePattern(Session& s, std::string_view name) {
    return add(patterns_, s.patterns, s, name);
}
bool PubSub::unsubscribePattern(Session& s, std::string_view name) {
    return drop(patterns_, s.patterns, s, name);
}

void PubSub::removeSession(Session& session) {
    while (!session.channels.empty()) unsubscribe(session, std::string(*session.channels.begin()));
    while (!session.patterns.empty()) unsubscribePattern(session, std::string(*session.patterns.begin()));
}

std::size_t PubSub::publish(std::string_view channel, std::string_view message) {
    std::size_t delivered = 0;
    if (auto* entry = channels_.find(channel)) {
        for (Session* session : entry->value) {
            reply::array(session->out, 3);
            reply::bulk(session->out, "message");
            reply::bulk(session->out, channel);
            reply::bulk(session->out, message);
            session->onPushed();
            ++delivered;
        }
    }
    patterns_.forEach([&](const auto& entry) {
        if (!globMatch(entry.key, channel)) return;
        for (Session* session : entry.value) {
            reply::array(session->out, 4);
            reply::bulk(session->out, "pmessage");
            reply::bulk(session->out, entry.key);
            reply::bulk(session->out, channel);
            reply::bulk(session->out, message);
            session->onPushed();
            ++delivered;
        }
    });
    return delivered;
}

std::size_t PubSub::subscriberCount(std::string_view channel) {
    auto* entry = channels_.find(channel);
    return entry ? entry->value.size() : 0;
}

}  // namespace mr
