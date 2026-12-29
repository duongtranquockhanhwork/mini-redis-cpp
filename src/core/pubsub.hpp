#pragma once

#include <string_view>
#include <unordered_set>

#include "core/session.hpp"
#include "ds/dict.hpp"

namespace mr {

class PubSub {
public:
    using Subscribers = std::unordered_set<Session*>;

    // Each returns false if nothing changed.
    bool subscribe(Session& session, std::string_view channel);
    bool unsubscribe(Session& session, std::string_view channel);
    bool subscribePattern(Session& session, std::string_view pattern);
    bool unsubscribePattern(Session& session, std::string_view pattern);
    void removeSession(Session& session);

    // Returns the number of messages delivered. Delivery is at most once:
    // nobody subscribed means the message is gone.
    std::size_t publish(std::string_view channel, std::string_view message);

    std::size_t subscriberCount(std::string_view channel);
    std::size_t patternCount() const { return patterns_.size(); }
    template <class F>
    void forEachChannel(F&& f) const {
        channels_.forEach([&](const auto& entry) { f(std::string_view(entry.key)); });
    }

private:
    Dict<Subscribers> channels_;
    Dict<Subscribers> patterns_;
};

}  // namespace mr
