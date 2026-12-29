#include "core/config.hpp"

#include <array>
#include <utility>

#include "util/strings.hpp"

namespace mr {
namespace {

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
bool assignByName(const Names& names, std::string_view text, T& out) {
    for (const auto& [name, candidate] : names) {
        if (equalsIgnoreCase(name, text)) {
            out = candidate;
            return true;
        }
    }
    return false;
}

template <class T>
bool assignNumber(std::string_view text, std::int64_t min, std::int64_t max, T& out) {
    const auto value = parseInt(text);
    if (!value || *value < min || *value > max) return false;
    out = static_cast<T>(*value);
    return true;
}

bool assignMemory(std::string_view text, std::uint64_t& out) {
    const auto value = parseMemory(text);
    if (value) out = *value;
    return value.has_value();
}

}  // namespace

std::vector<Config::Setting> Config::list() const {
    return {
        {"bind", bind},
        {"port", std::to_string(port)},
        {"maxclients", std::to_string(maxClients)},
        {"maxmemory", std::to_string(maxMemory)},
        {"maxmemory-policy", nameOf(kPolicies, evictionPolicy)},
        {"maxmemory-samples", std::to_string(evictionSamples)},
        {"appendonly", appendOnly ? "yes" : "no"},
        {"appendfilename", appendFile},
        {"appendfsync", nameOf(kFsync, fsync)},
        {"auto-aof-rewrite-percentage", std::to_string(rewritePercentage)},
        {"auto-aof-rewrite-min-size", std::to_string(rewriteMinSize)},
        {"save", ""},  // no RDB snapshots; redis-benchmark asks for this
    };
}

Config::SetResult Config::set(std::string_view rawName, std::string_view value, bool atRuntime) {
    const std::string name = toLower(rawName);
    const auto result = [](bool ok) { return ok ? SetResult::Ok : SetResult::InvalidValue; };

    if (name == "maxmemory") return result(assignMemory(value, maxMemory));
    if (name == "maxmemory-policy") return result(assignByName(kPolicies, value, evictionPolicy));
    if (name == "maxmemory-samples") return result(assignNumber(value, 1, 64, evictionSamples));
    if (name == "appendfsync") return result(assignByName(kFsync, value, fsync));
    if (name == "auto-aof-rewrite-percentage") {
        return result(assignNumber(value, 0, 1'000'000, rewritePercentage));
    }
    if (name == "auto-aof-rewrite-min-size") return result(assignMemory(value, rewriteMinSize));

    const bool startupOnly = name == "bind" || name == "port" || name == "maxclients" ||
                             name == "appendonly" || name == "appendfilename";
    if (!startupOnly) return SetResult::UnknownName;
    if (atRuntime) return SetResult::NotAtRuntime;

    if (name == "bind") bind = value;
    if (name == "port") return result(assignNumber(value, 1, 65535, port));
    if (name == "maxclients") return result(assignNumber(value, 1, 1'000'000, maxClients));
    if (name == "appendfilename") appendFile = value;
    if (name == "appendonly") {
        appendOnly = equalsIgnoreCase(value, "yes");
        return result(appendOnly || equalsIgnoreCase(value, "no"));
    }
    return SetResult::Ok;
}

}  // namespace mr
