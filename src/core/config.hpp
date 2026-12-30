#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/keyspace.hpp"

namespace mr {

enum class FsyncPolicy { Always, EverySecond, Never };

struct Config {
    std::string bind = "127.0.0.1";
    std::uint16_t port = 6379;
    std::size_t maxClients = 10000;
    std::string password;  // empty means that none is needed

    std::uint64_t maxMemory = 0;  // 0 means no limit
    EvictionPolicy evictionPolicy = EvictionPolicy::NoEviction;
    std::size_t evictionSamples = 5;

    bool appendOnly = false;
    std::string appendFile = "appendonly.aof";
    FsyncPolicy fsync = FsyncPolicy::EverySecond;
    std::uint64_t rewritePercentage = 100;  // 0 disables automatic rewrites
    std::uint64_t rewriteMinSize = 64ULL << 20;

    bool statusPage = true;  // for browsers, see net/status_page.hpp

    std::string replicaOf;        // "host port" of the primary, empty for none
    std::string primaryPassword;  // to log in there
    std::size_t replicationBacklog = 1ULL << 20;

    std::int64_t slowLogMicros = 10'000;  // negative disables the slow log
    std::size_t slowLogLength = 128;

    struct Setting {
        std::string name;
        std::string value;
    };
    std::vector<Setting> list() const;

    enum class SetResult { Ok, UnknownName, InvalidValue, NotAtRuntime };
    SetResult set(std::string_view name, std::string_view value, bool atRuntime);

    // One "name value" per line, # for comments, values in double quotes if
    // they contain spaces. Returns an error message, empty on success.
    std::string loadFile(const std::string& path);
};

}  // namespace mr
