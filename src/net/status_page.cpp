#include "net/status_page.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <cstdio>

#include "net/web_files.hpp"
#include "persistence/aof.hpp"
#include "replication/replication.hpp"
#include "util/strings.hpp"

namespace mr {
namespace {

// Writes one JSON value from front to back; the caller keeps the nesting right.
class Json {
public:
    Json& open(char bracket) {
        separate();
        text_ += bracket;
        first_ = true;
        return *this;
    }
    Json& close(char bracket) {
        text_ += bracket;
        first_ = false;
        return *this;
    }
    Json& key(std::string_view name) {
        value(name);
        text_ += ':';
        first_ = true;
        return *this;
    }
    Json& value(std::string_view s) {
        separate();
        text_ += '"';
        for (const char c : s) {
            if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) {
                char escaped[8];
                std::snprintf(escaped, sizeof escaped, "\\u%04x", static_cast<unsigned>(c));
                text_ += escaped;
            } else {
                text_ += c;
            }
        }
        text_ += '"';
        return *this;
    }
    Json& value(const char* s) { return value(std::string_view(s)); }
    Json& value(bool b) { return raw(b ? "true" : "false"); }
    Json& value(std::integral auto n) { return raw(std::to_string(n)); }
    template <typename T>
    Json& field(std::string_view name, const T& v) {
        return key(name).value(v);
    }
    std::string take() { return std::move(text_); }

private:
    Json& raw(std::string_view s) {
        separate();
        text_ += s;
        return *this;
    }
    void separate() {
        if (!first_) text_ += ',';
        first_ = false;
    }
    std::string text_;
    bool first_ = true;
};

void describe(Json& json, const Replication& replication, std::int64_t now) {
    const std::uint64_t offset = replication.stream().offset();
    if (const PrimaryLink* link = replication.link()) {
        json.key("primary").open('{');
        json.field("address", link->host() + ":" + std::to_string(link->port()));
        json.field("connected", link->state() == PrimaryLink::State::Following);
        json.field("copying", link->state() == PrimaryLink::State::Copying);
        json.field("silentFor", link->secondsSinceContact(now));
        json.close('}');
    }
    json.key("replicas").open('[');
    for (const auto& [session, replica] : replication.replicas()) {
        const bool following = replica.stage == Replication::Stage::Following;
        json.open('{').field("address", replica.address()).field("following", following);
        json.field("behind", offset - std::min(offset, replica.confirmed)).close('}');
    }
    json.close(']');
}

std::string statusJson(Engine& engine) {
    const Stats& stats = engine.stats();
    const Config& config = engine.config();
    Keyspace& db = engine.db();
    Json json;
    json.open('{');
    json.field("version", MINI_REDIS_VERSION).field("startedAt", stats.startedAt).field("now", db.now());
    json.field("keys", db.size()).field("expiring", db.expiringCount());
    json.field("memory", engine.usedMemory()).field("maxMemory", config.maxMemory);
    json.field("clients", engine.clientCount() - 1);  // this request is not one
    json.field("blocked", engine.blockedClients());
    json.field("calls", stats.totalCommands);
    json.field("hits", stats.keyspaceHits).field("misses", stats.keyspaceMisses);
    json.field("expired", stats.expiredKeys).field("evicted", stats.evictedKeys);
    if (const Aof* aof = engine.aof()) {
        json.key("log").open('{').field("size", aof->size()).field("rewrites", aof->rewriteCount());
        json.field("rewriting", aof->rewriting()).field("healthy", aof->healthy()).close('}');
    }
    if (engine.replication()) describe(json, *engine.replication(), db.now());
    json.key("commands").open('[');
    engine.commands().forEach([&](const auto& entry) {
        if (entry.value.calls == 0) return;
        json.open('{').field("name", entry.key).field("calls", entry.value.calls);
        json.field("micros", entry.value.micros).close('}');
    });
    json.close(']').close('}');
    return json.take();
}

std::string respond(std::string_view status, std::string_view type, std::string_view body) {
    std::string out = "HTTP/1.1 ";
    out.append(status).append("\r\nContent-Type: ").append(type);
    out.append("; charset=utf-8\r\nContent-Length: ").append(std::to_string(body.size()));
    out.append(
        "\r\nConnection: close\r\nCache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\nCross-Origin-Resource-Policy: same-origin\r\n"
        "Content-Security-Policy: default-src 'none'; style-src 'self'; script-src 'self'; "
        "connect-src 'self'; img-src data:; base-uri 'none'; form-action 'none'; "
        "frame-ancestors 'none'\r\n\r\n");
    return out.append(body);
}

std::string refuse(std::string_view status, std::string_view why) {
    return respond(status, "text/plain", std::string(why) + "\n");
}

std::string_view header(std::string_view request, std::string_view name) {
    for (std::size_t start = request.find("\r\n"); start != std::string_view::npos;) {
        start += 2;
        const std::size_t end = request.find("\r\n", start);
        const std::string_view line = request.substr(start, end - start);
        const std::size_t colon = line.find(':');
        if (colon != std::string_view::npos && equalsIgnoreCase(line.substr(0, colon), name)) {
            const std::size_t value = line.find_first_not_of(" \t", colon + 1);
            return value == std::string_view::npos ? std::string_view{} : line.substr(value);
        }
        start = end;
    }
    return {};
}

// A website can point its own name at 127.0.0.1 once a visitor has loaded it,
// and then read whatever is served there. The browser still sends that name, so
// only names that nobody else can own are accepted.
bool isLocalName(std::string_view host) {
    if (host.starts_with('[')) return true;  // an IPv6 address
    const std::string name(host.substr(0, host.find(':')));
    in_addr address{};
    return equalsIgnoreCase(name, "localhost") || ::inet_pton(AF_INET, name.c_str(), &address) == 1;
}

}  // namespace

std::optional<std::string> answerHttp(Engine& engine, std::string_view request) {
    // Anything but GET is a web page trying to smuggle in commands: they would
    // be in the body, which is never looked at.
    if (!request.starts_with("GET ")) return refuse("405 Method Not Allowed", "This is not a web server.");
    const std::size_t end = request.find("\r\n\r\n");
    if (end == std::string_view::npos) {
        if (request.size() > 16 * 1024) return refuse("431 Request Header Fields Too Large", "Too long.");
        return std::nullopt;
    }
    request = request.substr(0, end + 2);
    if (!engine.config().statusPage) return refuse("404 Not Found", "The status page is turned off.");
    if (!engine.config().password.empty()) {
        return refuse("403 Forbidden", "There is no status page while the server requires a password.");
    }
    if (!isLocalName(header(request, "host"))) {
        return refuse("403 Forbidden", "Open this page as localhost or by the server's IP address.");
    }
    std::string_view path = request.substr(4, request.find(' ', 4) - 4);
    path = path.substr(0, path.find('?'));
    if (path == "/status.json") return respond("200 OK", "application/json", statusJson(engine));
    for (const WebFile& file : kWebFiles) {
        if (path == file.path) return respond("200 OK", file.type, file.content);
    }
    return refuse("404 Not Found", "Nothing here. The status page is at /");
}

}  // namespace mr
