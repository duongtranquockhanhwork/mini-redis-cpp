#include <limits>

#include "commands/commands.hpp"
#include "replication/replication.hpp"

namespace mr {
namespace {

void ping(Command& c) {
    if (c.args.size() > 2) return void(c.wrongArity());
    if (c.session.subscriptionCount() > 0 && !c.session.resp3) {
        // In this mode every reply has to look like a message.
        c.reply.array(2);
        c.reply.bulk("pong");
        return c.reply.bulk(c.args.size() == 2 ? c.args[1] : "");
    }
    c.args.size() == 2 ? c.reply.bulk(c.args[1]) : c.reply.simple("PONG");
}

void echo(Command& c) { c.reply.bulk(c.args[1]); }

void quit(Command& c) {
    c.reply.ok();
    c.session.closeAfterReply = true;
}

void select(Command& c) {
    if (c.args[1] != "0") return void(c.fail("ERR DB index is out of range"));
    c.reply.ok();
}

// Takes the same time wherever the first difference is.
bool samePassword(std::string_view given, std::string_view expected) {
    std::size_t difference = given.size() ^ expected.size();
    for (std::size_t i = 0; i < given.size(); ++i) {
        difference |= static_cast<unsigned char>(given[i]) ^
                      static_cast<unsigned char>(expected.empty() ? 0 : expected[i % expected.size()]);
    }
    return difference == 0;
}

bool authenticate(Command& c, std::string_view user, std::string_view password) {
    const std::string& expected = c.engine.config().password;
    if (user != "default" || (!expected.empty() && !samePassword(password, expected))) {
        return c.fail("WRONGPASS invalid username-password pair or user is disabled.");
    }
    c.session.authenticated = true;
    return true;
}

void auth(Command& c) {
    if (c.args.size() > 3) return void(c.syntaxError());
    if (c.args.size() == 2 && c.engine.config().password.empty()) {
        return void(
            c.fail("ERR AUTH <password> called without any password configured for the default user. "
                   "Are you sure your configuration is correct?"));
    }
    if (authenticate(c, c.args.size() == 3 ? c.args[1] : "default", c.args.back())) c.reply.ok();
}

bool validName(Command& c, std::string_view name) {
    for (const char ch : name) {
        if (ch < '!' || ch > '~') {
            return c.fail("ERR Client names cannot contain spaces, newlines or special characters.");
        }
    }
    return true;
}

void hello(Command& c) {
    bool resp3 = c.session.resp3;
    if (c.args.size() > 1) {
        const auto version = parseInt(c.args[1]);
        if (!version) return void(c.fail("ERR Protocol version is not an integer or out of range"));
        if (*version != 2 && *version != 3) return void(c.fail("NOPROTO unsupported protocol version"));
        resp3 = *version == 3;
    }
    std::optional<std::string_view> name;
    for (std::size_t i = 2; i < c.args.size(); ++i) {
        if (equalsIgnoreCase(c.args[i], "auth") && i + 2 < c.args.size()) {
            if (!authenticate(c, c.args[i + 1], c.args[i + 2])) return;
            i += 2;
        } else if (equalsIgnoreCase(c.args[i], "setname") && i + 1 < c.args.size()) {
            name = c.args[++i];
            if (!validName(c, *name)) return;
        } else {
            return void(
                c.fail("ERR Syntax error in HELLO option '" + std::string(c.args[i].substr(0, 128)) + "'"));
        }
    }
    if (!c.session.authenticated) {
        return void(
            c.fail("NOAUTH HELLO must be called with the client already authenticated, otherwise the HELLO "
                   "<proto> AUTH "
                   "<user> <pass> option can be used to authenticate the client and select the RESP protocol "
                   "version "
                   "at the same time"));
    }
    if (name) c.session.name = *name;
    c.session.resp3 = resp3;

    ReplyWriter reply = c.session.reply();  // in the version just chosen
    reply.map(7);
    reply.bulk("server");
    reply.bulk("mini-redis");
    reply.bulk("version");
    reply.bulk(kCompatibleVersion);
    reply.bulk("proto");
    reply.integer(resp3 ? 3 : 2);
    reply.bulk("id");
    reply.integer(c.session.id);
    reply.bulk("mode");
    reply.bulk("standalone");
    reply.bulk("role");
    reply.bulk(c.engine.replication() && c.engine.replication()->link() ? "replica" : "master");
    reply.bulk("modules");
    reply.array(0);
}

void reset(Command& c) {
    Session& session = c.session;
    if (session.isReplica) return void(c.fail("ERR can only reset normal client connections"));
    session.transaction.reset();
    c.engine.unwatchAll(session);
    c.engine.pubsub().removeSession(session);
    c.engine.setMonitoring(session, false);
    session.name.clear();
    session.resp3 = false;
    session.authenticated = c.engine.config().password.empty();
    session.reply().simple("RESET");
}

std::string describe(const Session& session, std::int64_t now) {
    std::string flags;
    if (session.isReplica) flags += 'S';
    if (session.monitoring) flags += 'O';
    if (session.subscriptionCount() > 0) flags += 'P';
    if (session.transaction) flags += 'x';
    if (session.blocked) flags += 'b';
    const auto queued =
        session.transaction ? static_cast<std::int64_t>(session.transaction->commands.size()) : -1;

    std::string line;
    const auto field = [&](std::string_view name, const std::string& value) {
        if (!line.empty()) line += ' ';
        line.append(name).append("=").append(value);
    };
    field("id", std::to_string(session.id));
    field("addr", session.address);
    field("name", session.name);
    field("age", std::to_string((now - session.connectedAt) / 1000));
    field("idle", std::to_string((now - session.lastActiveAt) / 1000));
    field("flags", flags.empty() ? "N" : flags);
    field("db", "0");
    field("sub", std::to_string(session.channels.size()));
    field("psub", std::to_string(session.patterns.size()));
    field("multi", std::to_string(queued));
    field("omem", std::to_string(session.out.size()));
    field("cmd", session.lastCommand.empty() ? "NULL" : std::string(session.lastCommand));
    field("user", "default");
    field("resp", session.resp3 ? "3" : "2");
    return line + "\n";
}

// CLIENT KILL ip:port, or CLIENT KILL [ID id] [ADDR ip:port] [SKIPME yes|no]
void clientKill(Command& c) {
    const bool oldForm = c.args.size() == 3;
    std::optional<std::int64_t> id;
    std::string_view address = oldForm ? c.args[2] : "";
    bool skipMe = !oldForm;
    for (std::size_t i = 2; !oldForm && i < c.args.size(); i += 2) {
        if (i + 1 >= c.args.size()) return void(c.syntaxError());
        const auto value = c.args[i + 1];
        if (equalsIgnoreCase(c.args[i], "id")) {
            id = parseInt(value);
            if (!id || *id < 1) return void(c.fail("ERR client-id should be greater than 0"));
        } else if (equalsIgnoreCase(c.args[i], "addr")) {
            address = value;
        } else if (equalsIgnoreCase(c.args[i], "skipme") &&
                   (equalsIgnoreCase(value, "yes") || equalsIgnoreCase(value, "no"))) {
            skipMe = equalsIgnoreCase(value, "yes");
        } else {
            return void(c.syntaxError());
        }
    }
    std::int64_t killed = 0;
    for (const auto& [sessionId, session] : c.engine.sessions()) {
        if (id && sessionId != static_cast<std::uint64_t>(*id)) continue;
        if (!address.empty() && session->address != address) continue;
        const bool isMe = session == &c.session;
        if (isMe && skipMe) continue;
        isMe ? void(session->closeAfterReply = true) : session->disconnect();
        ++killed;
    }
    if (!oldForm) return c.reply.integer(killed);
    killed > 0 ? c.reply.ok() : void(c.fail("ERR No such client"));
}

void clientUnblock(Command& c) {
    const bool withError = c.args.size() == 4 && equalsIgnoreCase(c.args[3], "error");
    if (c.args.size() == 4 && !withError && !equalsIgnoreCase(c.args[3], "timeout")) {
        return void(c.fail("ERR CLIENT UNBLOCK reason should be TIMEOUT or ERROR"));
    }
    std::int64_t id = 0;
    if (!c.parse(c.args[2], id)) return;
    const auto& all = c.engine.sessions();
    const auto found = all.find(static_cast<std::uint64_t>(id));
    const bool blocked = found != all.end() && found->second->blocked;
    if (blocked) {
        c.engine.unblock(*found->second, withError ? "UNBLOCKED client unblocked via CLIENT UNBLOCK" : "");
    }
    c.reply.integer(blocked);
}

void client(Command& c) {
    const std::string action = toLower(c.args[1].substr(0, 128));
    const std::size_t count = c.args.size();
    if (action == "id" && count == 2) {
        c.reply.integer(c.session.id);
    } else if (action == "getname" && count == 2) {
        c.session.name.empty() ? c.reply.null() : c.reply.bulk(c.session.name);
    } else if (action == "setname" && count == 3) {
        if (!validName(c, c.args[2])) return;
        c.session.name = c.args[2];
        c.reply.ok();
    } else if (action == "setinfo" && count == 4) {
        c.reply.ok();  // sent by client libraries on connect; informational
    } else if (action == "info" && count == 2) {
        c.reply.text(describe(c.session, c.db.now()));
    } else if (action == "list" && count == 2) {
        std::string all;
        for (const auto& [id, session] : c.engine.sessions()) all += describe(*session, c.db.now());
        c.reply.text(all);
    } else if (action == "kill" && count > 2) {
        clientKill(c);
    } else if (action == "unblock" && (count == 3 || count == 4)) {
        clientUnblock(c);
    } else {
        c.fail("ERR unknown subcommand or wrong number of arguments for '" + action + "'. Try CLIENT LIST.");
    }
}

constexpr CommandSpec kSpecs[] = {
    {"ping", -1, kWhileSubscribed, ping, "[message]", "Checks that the server answers"},
    {"echo", 2, kRead, echo, "message", "Returns the message"},
    {"quit", -1, kWhileSubscribed | kBeforeAuth | kNotQueued, quit, "", "Closes the connection"},
    {"select", 2, kRead, select, "index", "Does nothing: there is only database 0"},
    {"hello", -1, kBeforeAuth | kAdmin | kNotInMulti, hello,
     "[protover [AUTH username password] [SETNAME clientname]]", "Chooses the protocol version, 2 or 3"},
    {"auth", -2, kBeforeAuth | kAdmin | kNotInMulti, auth, "[username] password", "Logs in"},
    {"reset", 1, kWhileSubscribed | kBeforeAuth | kNotQueued, reset, "", "Makes the connection like new"},
    {"client", -2, kRead, client,
     "<ID|GETNAME|SETNAME connection-name|INFO|LIST|KILL ip:port|UNBLOCK client-id [TIMEOUT|ERROR]>",
     "Information about connections, and control over them"},
};

}  // namespace

std::span<const CommandSpec> connectionCommands() { return kSpecs; }

}  // namespace mr
