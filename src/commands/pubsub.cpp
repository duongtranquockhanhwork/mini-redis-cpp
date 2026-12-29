#include "commands/commands.hpp"

namespace mr {
namespace {

void confirm(Command& c, std::string_view kind, std::optional<std::string_view> channel) {
    reply::array(c.out, 3);
    reply::bulk(c.out, kind);
    channel ? reply::bulk(c.out, *channel) : reply::null(c.out);
    reply::integer(c.out, static_cast<std::int64_t>(c.session.subscriptionCount()));
}

void subscribe(Command& c) {
    for (const auto channel : c.args.subspan(1)) {
        c.engine.pubsub().subscribe(c.session, channel);
        confirm(c, "subscribe", channel);
    }
}

void psubscribe(Command& c) {
    for (const auto pattern : c.args.subspan(1)) {
        c.engine.pubsub().subscribePattern(c.session, pattern);
        confirm(c, "psubscribe", pattern);
    }
}

// Without arguments: leave everything.
std::vector<std::string> targets(const Command& c, const std::set<std::string, std::less<>>& all) {
    if (c.args.size() == 1) return {all.begin(), all.end()};
    return {c.args.begin() + 1, c.args.end()};
}

void unsubscribe(Command& c) {
    const auto names = targets(c, c.session.channels);
    for (const auto& name : names) {
        c.engine.pubsub().unsubscribe(c.session, name);
        confirm(c, "unsubscribe", name);
    }
    if (names.empty()) confirm(c, "unsubscribe", std::nullopt);
}

void punsubscribe(Command& c) {
    const auto names = targets(c, c.session.patterns);
    for (const auto& name : names) {
        c.engine.pubsub().unsubscribePattern(c.session, name);
        confirm(c, "punsubscribe", name);
    }
    if (names.empty()) confirm(c, "punsubscribe", std::nullopt);
}

void publish(Command& c) {
    reply::integer(c.out, static_cast<std::int64_t>(c.engine.pubsub().publish(c.args[1], c.args[2])));
}

void pubsub(Command& c) {
    PubSub& hub = c.engine.pubsub();
    const auto action = c.args[1];
    if (equalsIgnoreCase(action, "channels") && c.args.size() <= 3) {
        const std::string_view pattern = c.args.size() == 3 ? c.args[2] : "*";
        std::vector<std::string_view> found;
        hub.forEachChannel([&](std::string_view channel) {
            if (globMatch(pattern, channel)) found.push_back(channel);
        });
        reply::array(c.out, found.size());
        for (const auto channel : found) reply::bulk(c.out, channel);
    } else if (equalsIgnoreCase(action, "numsub")) {
        reply::array(c.out, (c.args.size() - 2) * 2);
        for (const auto channel : c.args.subspan(2)) {
            reply::bulk(c.out, channel);
            reply::integer(c.out, static_cast<std::int64_t>(hub.subscriberCount(channel)));
        }
    } else if (equalsIgnoreCase(action, "numpat") && c.args.size() == 2) {
        reply::integer(c.out, static_cast<std::int64_t>(hub.patternCount()));
    } else {
        c.fail("ERR unknown subcommand '" + std::string(action.substr(0, 128)) + "'. Try PUBSUB CHANNELS.");
    }
}

constexpr CommandSpec kSpecs[] = {
    {"subscribe", -2, kWhileSubscribed, subscribe},
    {"unsubscribe", -1, kWhileSubscribed, unsubscribe},
    {"psubscribe", -2, kWhileSubscribed, psubscribe},
    {"punsubscribe", -1, kWhileSubscribed, punsubscribe},
    {"publish", 3, kRead, publish},
    {"pubsub", -2, kRead, pubsub},
};

}  // namespace

std::span<const CommandSpec> pubsubCommands() { return kSpecs; }

}  // namespace mr
