#include "core/config.hpp"

#include <array>
#include <fstream>
#include <utility>

#include "util/strings.hpp"

namespace mr {
namespace {

using Text = std::string_view;

constexpr std::array<std::pair<const char*, EvictionPolicy>, 5> kPolicies{{
    {"noeviction", EvictionPolicy::NoEviction},
    {"allkeys-lru", EvictionPolicy::AllKeysLru},
    {"allkeys-random", EvictionPolicy::AllKeysRandom},
    {"volatile-lru", EvictionPolicy::VolatileLru},
    {"volatile-ttl", EvictionPolicy::VolatileTtl},
}};

constexpr std::array<std::pair<const char*, FsyncPolicy>, 3> kFsync{{
    {"always", FsyncPolicy::Always},
    {"everysec", FsyncPolicy::EverySecond},
    {"no", FsyncPolicy::Never},
}};

template <class Names, class T>
std::string nameOf(const Names& names, T value) {
    for (const auto& [name, candidate] : names) {
        if (candidate == value) return name;
    }
    return "";
}

template <class Names, class T>
bool assignByName(const Names& names, Text text, T& out) {
    for (const auto& [name, candidate] : names) {
        if (equalsIgnoreCase(name, text)) {
            out = candidate;
            return true;
        }
    }
    return false;
}

template <class T>
bool assignNumber(Text text, std::int64_t min, std::int64_t max, T& out) {
    const auto value = parseInt(text);
    if (!value || *value < min || *value > max) return false;
    out = static_cast<T>(*value);
    return true;
}

bool assignMemory(Text text, std::uint64_t& out) {
    const auto value = parseMemory(text);
    if (value) out = *value;
    return value.has_value();
}

bool assignText(Text text, std::string& out) {
    out = text;
    return true;
}

std::string yesOrNo(bool on) { return on ? "yes" : "no"; }

bool assignSwitch(Text text, bool& on) {
    on = equalsIgnoreCase(text, "yes");
    return on || equalsIgnoreCase(text, "no");
}

struct Option {
    const char* name;
    bool atRuntime;  // may be changed with CONFIG SET
    std::string (*get)(const Config&);
    bool (*set)(Config&, Text);
};

constexpr Option kOptions[] = {
    {"bind", false, [](const Config& c) { return c.bind; },
     [](Config& c, Text v) { return assignText(v, c.bind); }},
    {"port", false, [](const Config& c) { return std::to_string(c.port); },
     [](Config& c, Text v) { return assignNumber(v, 1, 65535, c.port); }},
    {"maxclients", false, [](const Config& c) { return std::to_string(c.maxClients); },
     [](Config& c, Text v) { return assignNumber(v, 1, 1'000'000, c.maxClients); }},
    {"requirepass", true, [](const Config& c) { return c.password; },
     [](Config& c, Text v) { return assignText(v, c.password); }},
    {"maxmemory", true, [](const Config& c) { return std::to_string(c.maxMemory); },
     [](Config& c, Text v) { return assignMemory(v, c.maxMemory); }},
    {"maxmemory-policy", true, [](const Config& c) { return nameOf(kPolicies, c.evictionPolicy); },
     [](Config& c, Text v) { return assignByName(kPolicies, v, c.evictionPolicy); }},
    {"maxmemory-samples", true, [](const Config& c) { return std::to_string(c.evictionSamples); },
     [](Config& c, Text v) { return assignNumber(v, 1, 64, c.evictionSamples); }},
    {"status-page", true, [](const Config& c) { return yesOrNo(c.statusPage); },
     [](Config& c, Text v) { return assignSwitch(v, c.statusPage); }},
    {"appendonly", false, [](const Config& c) { return yesOrNo(c.appendOnly); },
     [](Config& c, Text v) { return assignSwitch(v, c.appendOnly); }},
    {"appendfilename", false, [](const Config& c) { return c.appendFile; },
     [](Config& c, Text v) { return assignText(v, c.appendFile); }},
    {"appendfsync", true, [](const Config& c) { return nameOf(kFsync, c.fsync); },
     [](Config& c, Text v) { return assignByName(kFsync, v, c.fsync); }},
    {"auto-aof-rewrite-percentage", true, [](const Config& c) { return std::to_string(c.rewritePercentage); },
     [](Config& c, Text v) { return assignNumber(v, 0, 1'000'000, c.rewritePercentage); }},
    {"auto-aof-rewrite-min-size", true, [](const Config& c) { return std::to_string(c.rewriteMinSize); },
     [](Config& c, Text v) { return assignMemory(v, c.rewriteMinSize); }},
    {"replicaof", false, [](const Config& c) { return c.replicaOf; },
     [](Config& c, Text v) { return assignText(v, c.replicaOf); }},
    {"masterauth", true, [](const Config& c) { return c.primaryPassword; },
     [](Config& c, Text v) { return assignText(v, c.primaryPassword); }},
    {"repl-backlog-size", true, [](const Config& c) { return std::to_string(c.replicationBacklog); },
     [](Config& c, Text v) { return assignMemory(v, c.replicationBacklog); }},
    {"slowlog-log-slower-than", true, [](const Config& c) { return std::to_string(c.slowLogMicros); },
     [](Config& c, Text v) { return assignNumber(v, -1, INT64_MAX, c.slowLogMicros); }},
    {"slowlog-max-len", true, [](const Config& c) { return std::to_string(c.slowLogLength); },
     [](Config& c, Text v) { return assignNumber(v, 0, 1'000'000, c.slowLogLength); }},
};

}  // namespace

std::vector<Config::Setting> Config::list() const {
    std::vector<Setting> all;
    for (const Option& option : kOptions) all.push_back({option.name, option.get(*this)});
    // Not options, but client tools ask for them.
    all.push_back({"databases", "1"});
    all.push_back({"save", ""});
    return all;
}

Config::SetResult Config::set(std::string_view name, std::string_view value, bool atRuntime) {
    for (const Option& option : kOptions) {
        if (!equalsIgnoreCase(option.name, name)) continue;
        if (atRuntime && !option.atRuntime) return SetResult::NotAtRuntime;
        return option.set(*this, value) ? SetResult::Ok : SetResult::InvalidValue;
    }
    return SetResult::UnknownName;
}

std::string Config::loadFile(const std::string& path) {
    std::ifstream file(path);
    if (!file) return "cannot read " + path;
    int number = 0;
    for (std::string line; std::getline(file, line);) {
        ++number;
        constexpr const char* kSpace = " \t\r";
        const Text text = line;
        const std::size_t name = text.find_first_not_of(kSpace);
        if (name == Text::npos || text[name] == '#') continue;
        const std::size_t nameEnd = std::min(text.find_first_of(kSpace, name), text.size());
        Text value = text.substr(nameEnd);
        value.remove_prefix(std::min(value.find_first_not_of(kSpace), value.size()));
        value = value.substr(0, value.find_last_not_of(kSpace) + 1);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
        }
        if (set(text.substr(name, nameEnd - name), value, false) != SetResult::Ok) {
            return path + ", line " + std::to_string(number) + ": bad option: " + line;
        }
    }
    return {};
}

}  // namespace mr
