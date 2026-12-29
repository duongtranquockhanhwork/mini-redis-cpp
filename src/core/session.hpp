#pragma once

#include <cstdint>
#include <set>
#include <string>

#include "util/buffer.hpp"

namespace mr {

// What the command layer knows about a client. The network layer derives from
// this; tests and AOF replay use it directly.
struct Session {
    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    virtual ~Session() = default;

    // Called when a message was queued outside the client's own command.
    virtual void onPushed() {}

    std::uint64_t id = 0;
    std::string name;
    Buffer out;
    bool closeAfterReply = false;
    std::set<std::string, std::less<>> channels;
    std::set<std::string, std::less<>> patterns;

    std::size_t subscriptionCount() const { return channels.size() + patterns.size(); }
};

}  // namespace mr
