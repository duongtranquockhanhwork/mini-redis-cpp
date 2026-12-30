#include "harness.hpp"
#include "test.hpp"

TEST(exec_runs_the_collected_commands) {
    Harness h;
    CHECK_EQ(h.run("MULTI"), "+OK\r\n");
    CHECK_EQ(h.run("SET k 1"), "+QUEUED\r\n");
    CHECK_EQ(h.run("INCR k"), "+QUEUED\r\n");
    CHECK_EQ(h.run("LPUSH k x"), "+QUEUED\r\n");  // fails later, without stopping the rest
    CHECK_EQ(h.run("GET k"), "+QUEUED\r\n");
    CHECK_EQ(h.run("EXEC"),
             "*4\r\n+OK\r\n:2\r\n-WRONGTYPE Operation against a key holding the wrong kind of "
             "value\r\n$1\r\n2\r\n");
    CHECK_EQ(h.run("EXEC"), "-ERR EXEC without MULTI\r\n");
}

TEST(exec_refuses_everything_after_a_bad_command) {
    Harness h;
    h.run("MULTI");
    h.run("SET k 1");
    CHECK(h.run("NOPE").starts_with("-ERR unknown command"));
    CHECK(h.run("EXEC").starts_with("-EXECABORT"));
    CHECK_EQ(h.run("EXISTS k"), ":0\r\n");
}

TEST(exec_checks_memory_before_it_starts) {
    Harness h;
    h.run("MULTI");
    h.run("SET k 1");
    h.engine.config().maxMemory = 1;
    CHECK(h.run("EXEC").starts_with("-EXECABORT Transaction discarded because of: OOM"));
    CHECK(!h.session.transaction);
}

TEST(watch_notices_every_kind_of_change) {
    for (const std::string change : {"SET k other", "DEL k", "EXPIRE k 100", "RENAME k elsewhere",
                                     "RENAME x k", "FLUSHALL", "COPY x k REPLACE", "APPEND k !"}) {
        Harness h;
        mr::Session other;
        h.open(other);
        h.run("MSET k 1 x 1");
        h.run("WATCH k");
        h.run(other, change);
        h.run("MULTI");
        h.run("SET result 1");
        CHECK_EQ(h.run("EXEC"), "*-1\r\n");
        CHECK_EQ(h.run("EXISTS result"), ":0\r\n");
        // The failed attempt is over; the next one starts fresh.
        h.run("MULTI");
        CHECK_EQ(h.run("EXEC"), "*0\r\n");
    }
}

TEST(watch_notices_expiry_but_ignores_reads_and_other_keys) {
    Harness h;
    h.run("SET k 1 PX 100");
    h.run("WATCH k");
    h.run("GET k");
    h.run("SET other 1");
    h.run("MULTI");
    CHECK_EQ(h.run("EXEC"), "*0\r\n");
    h.run("WATCH k");
    h.advance(100);
    h.run("MULTI");
    CHECK_EQ(h.run("EXEC"), "*-1\r\n");
}

TEST(blocked_clients_are_served_in_the_order_they_came) {
    Harness h;
    mr::Session first, second;
    h.open(first);
    h.open(second);
    CHECK_EQ(h.run(first, "BLPOP empty queue 0"), "");
    CHECK_EQ(h.run(second, "BLPOP queue 0"), "");
    CHECK_EQ(h.engine.blockedClients(), std::size_t{2});
    CHECK_EQ(h.run("RPUSH queue a"), ":1\r\n");
    CHECK_EQ(Harness::output(first), "*2\r\n$5\r\nqueue\r\n$1\r\na\r\n");
    CHECK_EQ(Harness::output(second), "");
    h.run("RPUSH queue b c");
    CHECK_EQ(Harness::output(second), "*2\r\n$5\r\nqueue\r\n$1\r\nb\r\n");
    CHECK_EQ(h.run("LRANGE queue 0 -1"), "*1\r\n$1\r\nc\r\n");
    CHECK_EQ(h.engine.blockedClients(), std::size_t{0});
}

TEST(blocked_moves_can_trigger_each_other) {
    Harness h;
    mr::Session one, two;
    h.open(one);
    h.open(two);
    h.run(one, "BLMOVE b c LEFT RIGHT 0");
    h.run(two, "BLMOVE a b LEFT RIGHT 0");
    h.run("RPUSH a x");
    CHECK_EQ(Harness::output(two), "$1\r\nx\r\n");
    CHECK_EQ(Harness::output(one), "$1\r\nx\r\n");
    CHECK_EQ(h.run("LRANGE c 0 -1"), "*1\r\n$1\r\nx\r\n");
}

TEST(blocked_clients_see_only_the_end_of_a_transaction) {
    Harness h;
    mr::Session waiting;
    h.open(waiting);
    h.run(waiting, "BLPOP queue 0");
    h.run("MULTI");
    h.run("RPUSH queue a b");
    h.run("LPOP queue");
    h.run("EXEC");
    CHECK_EQ(Harness::output(waiting), "*2\r\n$5\r\nqueue\r\n$1\r\nb\r\n");
}

TEST(blocked_clients_ignore_values_of_another_type) {
    Harness h;
    mr::Session waiting;
    h.open(waiting);
    h.run(waiting, "BZPOPMIN k 0");
    h.run("RPUSH k x");
    CHECK_EQ(Harness::output(waiting), "");
    h.run("DEL k");
    h.run("ZADD k 2 b 1 a");
    CHECK_EQ(Harness::output(waiting), "*3\r\n$1\r\nk\r\n$1\r\na\r\n$1\r\n1\r\n");
}

TEST(blocking_ends_at_the_timeout) {
    Harness h;
    mr::Session waiting;
    h.open(waiting);
    h.run(waiting, "BLPOP queue 0.5");
    CHECK_EQ(h.engine.idleMillis().value(), 500);
    h.advance(499);
    h.engine.housekeeping();
    CHECK_EQ(Harness::output(waiting), "");
    h.advance(1);
    h.engine.housekeeping();
    CHECK_EQ(Harness::output(waiting), "*-1\r\n");
    CHECK(!h.engine.idleMillis());
}

TEST(blocking_does_not_wait_inside_a_transaction) {
    Harness h;
    h.run("MULTI");
    h.run("BLPOP queue 0");
    CHECK_EQ(h.run("EXEC"), "*1\r\n*-1\r\n");
}

// A client can publish to a channel it listens to itself. The message must not
// end up in the middle of the reply to EXEC.
TEST(messages_wait_for_the_end_of_the_own_reply) {
    Harness h;
    h.run("HELLO 3");
    h.run("SUBSCRIBE news");
    h.run("MULTI");
    h.run("PUBLISH news hi");
    h.run("PING");
    CHECK_EQ(h.run("EXEC"), "*2\r\n:1\r\n+PONG\r\n>3\r\n$7\r\nmessage\r\n$4\r\nnews\r\n$2\r\nhi\r\n");
}

TEST(a_password_locks_everything_but_logging_in) {
    mr::Config config;
    config.password = "secret";
    Harness h(config);
    CHECK_EQ(h.run("GET k"), "-NOAUTH Authentication required.\r\n");
    CHECK(h.run("HELLO 3").starts_with("-NOAUTH"));
    CHECK(h.run("AUTH wrong").starts_with("-WRONGPASS"));
    CHECK(h.run("AUTH secre").starts_with("-WRONGPASS"));
    CHECK(h.run("AUTH secretsecret").starts_with("-WRONGPASS"));
    CHECK_EQ(h.run("GET k"), "-NOAUTH Authentication required.\r\n");
    CHECK_EQ(h.run("AUTH secret"), "+OK\r\n");
    CHECK_EQ(h.run("GET k"), "$-1\r\n");
    h.run("RESET");
    CHECK_EQ(h.run("GET k"), "-NOAUTH Authentication required.\r\n");
    CHECK(h.run("HELLO 3 AUTH default secret").starts_with("%7\r\n"));
    CHECK_EQ(h.run("GET k"), "_\r\n");
}
