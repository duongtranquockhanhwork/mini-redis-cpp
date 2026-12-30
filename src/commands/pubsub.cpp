#include "commands/commands.hpp"

namespace mr {
namespace {

void confirm(Command& c, std::string_view kind, std::optional<std::string_view> channel) {
    c.reply.push(3);
    c.reply.bulk(kind);
    channel ? c.reply.bulk(*channel) : c.reply.null();
    c.reply.integer(c.session.subscriptionCount());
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
std::vector<std::string> targets(const Command& c, const StringSet& all) {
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
    c.engine.forward(std::array<std::string_view, 3>{"PUBLISH", c.args[1], c.args[2]});
    c.reply.integer(c.engine.pubsub().publish(c.args[1], c.args[2]));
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
        c.reply.array(found.size());
        for (const auto channel : found) c.reply.bulk(channel);
    } else if (equalsIgnoreCase(action, "numsub")) {
        c.reply.array((c.args.size() - 2) * 2);
        for (const auto channel : c.args.subspan(2)) {
            c.reply.bulk(channel);
            c.reply.integer(hub.subscriberCount(channel));
        }
    } else if (equalsIgnoreCase(action, "numpat") && c.args.size() == 2) {
        c.reply.integer(hub.patternCount());
    } else {
        c.fail("ERR unknown subcommand '" + std::string(action.substr(0, 128)) + "'. Try PUBSUB CHANNELS.");
    }
}

// Subscribing answers once per channel, and the reply to EXEC promises exactly
// one answer per command, so the two do not go together.
constexpr unsigned kSubscription = kWhileSubscribed | kNotInMulti;

constexpr CommandSpec kSpecs[] = {
    {"subscribe", -2, kSubscription, subscribe, "channel [channel ...]", "Listens to channels"},
    {"unsubscribe", -1, kSubscription, unsubscribe, "[channel [channel ...]]", "Stops listening to channels"},
    {"psubscribe", -2, kSubscription, psubscribe, "pattern [pattern ...]",
     "Listens to all channels that match a pattern"},
    {"punsubscribe", -1, kSubscription, punsubscribe, "[pattern [pattern ...]]",
     "Stops listening to patterns"},
    {"publish", 3, kRead, publish, "channel message", "Sends a message to everyone who listens to a channel"},
    {"pubsub", -2, kRead, pubsub, "<CHANNELS [pattern]|NUMSUB [channel [channel ...]]|NUMPAT>",
     "Who listens to what"},
};

}  // namespace

std::span<const CommandSpec> pubsubCommands() { return kSpecs; }

}  // namespace mr
