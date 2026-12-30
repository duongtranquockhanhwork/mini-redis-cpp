#include "commands/commands.hpp"

namespace mr {
namespace {

void multi(Command& c) {
    if (c.session.transaction) return void(c.fail("ERR MULTI calls can not be nested"));
    c.session.transaction.emplace();
    c.reply.ok();
}

void exec(Command& c) {
    if (!c.session.transaction) return void(c.fail("ERR EXEC without MULTI"));
    const Transaction transaction = std::move(*c.session.transaction);
    c.session.transaction.reset();
    const bool conflict = c.engine.watchedKeyChanged(c.session);
    c.engine.unwatchAll(c.session);
    if (transaction.broken) {
        return void(c.fail("EXECABORT Transaction discarded because of previous errors."));
    }
    if (conflict) return c.reply.nullArray();
    c.engine.runTransaction(c.session, transaction);
}

void discard(Command& c) {
    if (!c.session.transaction) return void(c.fail("ERR DISCARD without MULTI"));
    c.session.transaction.reset();
    c.engine.unwatchAll(c.session);
    c.reply.ok();
}

void watch(Command& c) {
    if (c.session.transaction) return void(c.fail("ERR WATCH inside MULTI is not allowed"));
    for (const auto key : c.args.subspan(1)) c.engine.watch(c.session, key);
    c.reply.ok();
}

void unwatch(Command& c) {
    c.engine.unwatchAll(c.session);
    c.reply.ok();
}

constexpr CommandSpec kSpecs[] = {
    {"multi", 1, kNotQueued, multi, "", "Starts a transaction: the next commands are collected"},
    {"exec", 1, kNotQueued, exec, "", "Runs the collected commands, with nothing else in between"},
    {"discard", 1, kNotQueued, discard, "", "Forgets the collected commands"},
    {"watch", -2, kNotQueued, watch, "key [key ...]",
     "Makes EXEC do nothing if one of the keys changes before"},
    {"unwatch", 1, kRead, unwatch, "", "Forgets the watched keys"},
};

}  // namespace

std::span<const CommandSpec> transactionCommands() { return kSpecs; }

}  // namespace mr
