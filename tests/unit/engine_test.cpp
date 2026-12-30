#include "core/engine.hpp"

#include <algorithm>
#include <sstream>

#include "harness.hpp"
#include "test.hpp"
#include "util/memory.hpp"

TEST(commands_reject_bad_input_without_side_effects) {
    Harness h;
    CHECK_EQ(h.run("NOPE"), "-ERR unknown command 'NOPE'\r\n");
    CHECK_EQ(h.run("GET"), "-ERR wrong number of arguments for 'get' command\r\n");
    h.run("SET s text");
    CHECK(h.run("LPUSH s x").starts_with("-WRONGTYPE"));
    CHECK(h.run("INCR s").starts_with("-ERR value is not an integer"));
    CHECK(h.run("ZADD z 1 a oops b").starts_with("-ERR value is not a valid float"));
    CHECK_EQ(h.run("EXISTS z"), ":0\r\n");  // not even the valid pair was added
    CHECK(h.run("ZADD z XX 1 a").starts_with(":0"));
    CHECK_EQ(h.run("EXISTS z"), ":0\r\n");  // no empty sorted set left behind
}

TEST(incr_stops_at_the_int64_limit) {
    Harness h;
    h.run("SET n 9223372036854775806");
    CHECK_EQ(h.run("INCR n"), ":9223372036854775807\r\n");
    CHECK(h.run("INCR n").starts_with("-ERR increment or decrement would overflow"));
    CHECK_EQ(h.run("GET n"), "$19\r\n9223372036854775807\r\n");
}

TEST(keys_expire_exactly_at_their_deadline) {
    Harness h;
    h.run("SET k v PX 100");
    h.advance(99);
    CHECK_EQ(h.run("PTTL k"), ":1\r\n");
    h.advance(1);
    CHECK_EQ(h.run("GET k"), "$-1\r\n");
    CHECK_EQ(h.engine.stats().expiredKeys, std::uint64_t{1});
}

TEST(active_expiry_removes_keys_nobody_reads) {
    Harness h;
    for (int i = 0; i < 100; ++i) h.run("SET k" + std::to_string(i) + " v PX " + std::to_string(i + 1));
    h.run("SET forever v");
    h.advance(50);
    CHECK_EQ(h.engine.db().expireDue(20), std::size_t{20});  // bounded work
    CHECK_EQ(h.engine.db().expireDue(1000), std::size_t{30});
    CHECK_EQ(h.engine.db().size(), std::size_t{51});
    CHECK_EQ(h.engine.db().nextDeadline().value(), h.now + 1);
}

TEST(ttl_follows_the_documented_rules) {
    Harness h;
    h.run("SET k 1 EX 10");
    h.run("INCR k");
    CHECK_EQ(h.run("TTL k"), ":10\r\n");  // in-place change keeps the TTL
    h.run("SET k 1 KEEPTTL");
    CHECK_EQ(h.run("TTL k"), ":10\r\n");
    h.run("RENAME k k2");
    CHECK_EQ(h.run("TTL k2"), ":10\r\n");  // moves with the key
    h.run("SET k2 1");
    CHECK_EQ(h.run("TTL k2"), ":-1\r\n");  // plain SET clears it
    h.run("EXPIRE k2 -1");
    CHECK_EQ(h.run("EXISTS k2"), ":0\r\n");
    CHECK(h.run("SET k v EX 9223372036854775807").starts_with("-ERR invalid expire time"));
}

TEST(lru_eviction_keeps_the_hot_keys) {
    Harness h;
    const std::string value(1'000, 'x');
    const auto key = [](int i) { return "key:" + std::to_string(i); };
    for (int i = 0; i < 2'000; ++i) h.run("SET " + key(i) + " " + value);
    // Use the first 200 keys last.
    h.advance(1'000);
    for (int i = 0; i < 200; ++i) h.run("GET " + key(i));
    h.advance(1'000);

    // Room for roughly half of what is stored plus the incoming keys.
    h.engine.config().evictionPolicy = mr::EvictionPolicy::AllKeysLru;
    h.engine.config().maxMemory = h.engine.usedMemory() - 1'000 * 1'100;
    CHECK_EQ(h.run("SET trigger 1"), "+OK\r\n");
    while (h.engine.overMemoryLimit()) CHECK(h.engine.makeRoom());  // each call does a bounded part

    int hot = 0;
    for (int i = 0; i < 200; ++i) hot += h.run("EXISTS " + key(i)) == ":1\r\n";
    CHECK(h.engine.stats().evictedKeys > 800);
    CHECK(hot >= 180);  // about half would survive random eviction
}

TEST(noeviction_refuses_writes_but_serves_reads_and_deletes) {
    Harness h;
    h.run("SET k v");
    h.engine.config().maxMemory = 1;
    CHECK(h.run("SET other v").starts_with("-OOM"));
    CHECK_EQ(h.run("GET k"), "$1\r\nv\r\n");
    CHECK_EQ(h.run("DEL k"), ":1\r\n");
}

TEST(volatile_policies_never_touch_keys_without_ttl) {
    for (const auto policy : {mr::EvictionPolicy::VolatileLru, mr::EvictionPolicy::VolatileTtl}) {
        Harness h;
        h.run("SET keep v");
        h.run("SET late v PX 2000");
        h.run("SET soon v PX 1000");
        h.engine.config().evictionPolicy = policy;
        h.engine.db().evictOne(policy, 5);
        if (policy == mr::EvictionPolicy::VolatileTtl) CHECK_EQ(h.run("EXISTS soon"), ":0\r\n");
        h.engine.config().maxMemory = 1;
        CHECK(h.run("SET x v").starts_with("-OOM"));
        CHECK_EQ(h.run("DBSIZE"), ":1\r\n");
        CHECK_EQ(h.run("EXISTS keep"), ":1\r\n");
    }
}

TEST(pubsub_delivers_to_channels_and_patterns) {
    Harness h;
    mr::Session other;
    const std::string_view psub[] = {"PSUBSCRIBE", "news.*"};
    h.engine.execute(other, psub);
    other.out.clear();
    CHECK_EQ(h.run("PUBLISH news.tech hi"), ":1\r\n");
    CHECK_EQ(other.out.view(), "*4\r\n$8\r\npmessage\r\n$6\r\nnews.*\r\n$9\r\nnews.tech\r\n$2\r\nhi\r\n");
    other.out.clear();
    const std::string_view get[] = {"GET", "k"};
    h.engine.execute(other, get);
    CHECK(other.out.view().starts_with("-ERR Can't execute 'get'"));
    h.engine.pubsub().removeSession(other);
    CHECK_EQ(h.run("PUBLISH news.tech hi"), ":0\r\n");
}

TEST(memory_is_returned_after_flushall) {
    Harness h;
    h.run("SET warm up");
    h.run("FLUSHALL");
    const std::size_t before = mr::allocatedBytes();
    for (int i = 0; i < 1'000; ++i) {
        const std::string n = std::to_string(i);
        h.run("SET s" + n + " " + std::string(100, 'x') + " EX 100");
        h.run("ZADD z " + n + " m" + n);
        h.run("HSET h f" + n + " v");
        h.run("RPUSH l " + n);
        h.run("SADD set " + n);
    }
    h.run("FLUSHALL");
    // The expiry heap keeps its array; everything else must be gone.
    CHECK(mr::allocatedBytes() < before + 64 * 1024);
}
