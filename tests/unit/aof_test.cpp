#include "persistence/aof.hpp"

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "harness.hpp"
#include "test.hpp"

namespace {

struct TempDir {
    TempDir() {
        char name[] = "/tmp/mini-redis-test-XXXXXX";
        path = ::mkdtemp(name);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
    std::string file() const { return path + "/test.aof"; }
    std::string path;
};

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

void writeFile(const std::string& path, const std::string& bytes) {
    std::ofstream(path, std::ios::binary) << bytes;
}

// A harness with an AOF. Deliberately not flushed on destruction, so that
// dropping it models a crash.
struct Persistent : Harness {
    explicit Persistent(const std::string& path, std::int64_t at = 0) : aof(path, engine.config()) {
        if (at != 0) engine.freezeClock(now = at);
        loaded = aof.load(engine);
        if (loaded.ok) engine.attachAof(&aof);
    }
    mr::Aof aof;
    mr::Aof::LoadResult loaded;
};

constexpr const char* kSample[] = {
    "SET a 1", "RPUSH list a b c", "HSET hash f v", "SADD set m", "ZADD zset 1.5 m", "SET a 2", "DEL list",
};

}  // namespace

TEST(aof_restores_every_type) {
    TempDir dir;
    {
        Persistent p(dir.file());
        for (const char* line : kSample) p.run(line);
        CHECK(p.aof.close());
    }
    Persistent p(dir.file());
    CHECK(p.loaded.ok);
    CHECK_EQ(p.loaded.commands, std::uint64_t{7});
    CHECK_EQ(p.run("GET a"), "$1\r\n2\r\n");
    CHECK_EQ(p.run("EXISTS list"), ":0\r\n");
    CHECK_EQ(p.run("HGET hash f"), "$1\r\nv\r\n");
    CHECK_EQ(p.run("SISMEMBER set m"), ":1\r\n");
    CHECK_EQ(p.run("ZSCORE zset m"), "$3\r\n1.5\r\n");
}

// A crash can cut the file at any byte. Whatever the position, the server must
// start with exactly the commands that were complete and leave a clean file.
TEST(aof_recovers_from_truncation_at_every_byte) {
    TempDir dir;
    std::vector<std::size_t> boundaries{0};
    {
        Persistent p(dir.file());
        for (const char* line : kSample) {
            p.run(line);
            CHECK(p.aof.flush());
            boundaries.push_back(p.aof.size());
        }
    }
    const std::string full = readFile(dir.file());
    CHECK_EQ(full.size(), boundaries.back());

    for (std::size_t cut = 0; cut <= full.size(); ++cut) {
        writeFile(dir.file(), full.substr(0, cut));
        std::size_t complete = 0;
        while (complete + 1 < boundaries.size() && boundaries[complete + 1] <= cut) ++complete;

        {
            Persistent p(dir.file());
            CHECK(p.loaded.ok);
            CHECK_EQ(p.loaded.commands, std::uint64_t{complete});
            CHECK_EQ(p.loaded.truncatedBytes, std::uint64_t{cut - boundaries[complete]});
            p.run("SET after crash");
            CHECK(p.aof.close());
        }
        Persistent again(dir.file());
        CHECK(again.loaded.ok);
        CHECK_EQ(again.run("GET after"), "$5\r\ncrash\r\n");
    }
}

// The same for a transaction: after a crash either all of it is there or nothing.
TEST(aof_never_keeps_half_a_transaction) {
    TempDir dir;
    std::size_t start = 0;
    {
        Persistent p(dir.file());
        p.run("MSET from 100 to 0");
        CHECK(p.aof.flush());
        start = p.aof.size();
        for (const char* line :
             {"MULTI", "DECRBY from 30", "SADD log x", "INCRBY to 30", "SPOP log", "EXEC"}) {
            p.run(line);
        }
        CHECK(p.aof.close());
    }
    const std::string full = readFile(dir.file());
    for (std::size_t cut = start; cut <= full.size(); ++cut) {
        writeFile(dir.file(), full.substr(0, cut));
        const bool complete = cut == full.size();
        Persistent p(dir.file());
        CHECK(p.loaded.ok);
        CHECK_EQ(p.aof.size(), complete ? full.size() : start);
        CHECK_EQ(p.run("MGET from to"),
                 complete ? "*2\r\n$2\r\n70\r\n$2\r\n30\r\n" : "*2\r\n$3\r\n100\r\n$1\r\n0\r\n");
        CHECK_EQ(p.run("EXISTS log"), ":0\r\n");
    }
}

// Random choices and rounding must come out the same way after a restart.
TEST(aof_logs_what_happened_rather_than_what_was_asked) {
    TempDir dir;
    std::string members;
    {
        Persistent p(dir.file());
        for (int i = 0; i < 300; ++i) p.run("SADD set " + std::to_string(i));
        p.run("SPOP set 100");
        p.run("SPOP set");
        p.run("SET f 0.1");
        CHECK_EQ(p.run("INCRBYFLOAT f 0.2"), "$3\r\n0.3\r\n");
        p.run("RPUSH queue a b");
        p.run("BLMOVE queue done LEFT RIGHT 1");
        p.run("BRPOP queue 1");
        members = p.run("SUNION set");
        CHECK(p.aof.close());
    }
    Persistent p(dir.file());
    CHECK_EQ(p.run("SCARD set"), ":199\r\n");
    CHECK_EQ(p.run("SUNION set").size(), members.size());
    CHECK_EQ(p.run("GET f"), "$3\r\n0.3\r\n");
    CHECK_EQ(p.run("LRANGE done 0 -1"), "*1\r\n$1\r\na\r\n");
    CHECK_EQ(p.run("EXISTS queue"), ":0\r\n");
}

TEST(aof_refuses_damage_in_the_middle) {
    TempDir dir;
    {
        Persistent p(dir.file());
        for (const char* line : kSample) p.run(line);
        CHECK(p.aof.close());
    }
    std::string bytes = readFile(dir.file());
    bytes[bytes.size() / 2] = '\0';
    bytes[bytes.size() / 2 + 1] = '\0';
    bytes[bytes.size() / 2 + 2] = '\0';
    writeFile(dir.file(), bytes);
    Persistent p(dir.file());
    CHECK(!p.loaded.ok);
    CHECK(!p.loaded.error.empty());
    CHECK_EQ(readFile(dir.file()), bytes);  // left alone for inspection
}

// INCR on a live key keeps its TTL. If replay expired the key too early, INCR
// would recreate it without a TTL and a dead key would come back forever.
TEST(aof_replay_does_not_resurrect_expired_keys) {
    TempDir dir;
    Harness clock;
    {
        Persistent p(dir.file());
        p.run("SET counter 5 PX 100");
        p.advance(50);
        CHECK_EQ(p.run("INCR counter"), ":6\r\n");
        CHECK(p.aof.close());
    }
    Persistent p(dir.file(), clock.now + 1'000);
    CHECK(p.loaded.ok);
    CHECK_EQ(p.run("GET counter"), "$-1\r\n");
}

TEST(aof_logs_absolute_deadlines) {
    TempDir dir;
    Harness clock;
    {
        Persistent p(dir.file());
        p.run("SET k v EX 100");
        CHECK(p.aof.close());
    }
    // Restarting 60 s later must leave 40 s, not a fresh 100 s.
    Persistent p(dir.file(), clock.now + 60'000);
    CHECK_EQ(p.run("TTL k"), ":40\r\n");
}

TEST(aof_logs_evictions) {
    TempDir dir;
    {
        Persistent p(dir.file());
        p.run("SET a 1");
        p.run("SET b 2");
        CHECK(p.engine.db().evictOne(mr::EvictionPolicy::AllKeysRandom, 5));
        p.engine.housekeeping();
        CHECK(p.aof.close());
    }
    Persistent p(dir.file());
    CHECK_EQ(p.run("DBSIZE"), ":1\r\n");
}

TEST(aof_rewrite_keeps_writes_made_while_it_runs) {
    TempDir dir;
    {
        Persistent p(dir.file());
        for (int i = 0; i < 1'000; ++i) p.run("INCR counter");
        for (int i = 0; i < 300; ++i) p.run("RPUSH list " + std::to_string(i));
        p.run("SET ttl v EX 100");
        CHECK(p.aof.flush());
        const std::uint64_t before = p.aof.size();
        CHECK(p.aof.startRewrite(p.engine.db()));
        p.run("INCR counter");
        p.run("SET during rewrite");
        while (p.aof.rewriting()) {
            ::usleep(1'000);
            p.aof.tick(p.engine.db());
        }
        CHECK_EQ(p.aof.rewriteCount(), std::uint64_t{1});
        CHECK(p.aof.size() < before / 2);
        p.run("INCR counter");
        CHECK(p.aof.close());
    }
    Persistent p(dir.file());
    CHECK(p.loaded.ok);
    CHECK_EQ(p.run("GET counter"), "$4\r\n1002\r\n");
    CHECK_EQ(p.run("GET during"), "$7\r\nrewrite\r\n");
    CHECK_EQ(p.run("LLEN list"), ":300\r\n");
    CHECK_EQ(p.run("LINDEX list 299"), "$3\r\n299\r\n");
    CHECK_EQ(p.run("TTL ttl"), ":100\r\n");
}
