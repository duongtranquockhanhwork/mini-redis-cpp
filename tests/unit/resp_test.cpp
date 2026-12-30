#include "net/resp.hpp"

#include "test.hpp"
#include "util/random.hpp"

using mr::RespParser;
using Status = mr::RespParser::Status;

static std::string describe(mr::Args args) {
    std::string out;
    for (const auto arg : args) out.append("[").append(arg).append("]");
    return out;
}

// Parses everything available and returns the commands seen.
static std::string drain(RespParser& parser) {
    std::string out;
    while (parser.next() == Status::Ready) out += describe(parser.args()) + ";";
    if (!parser.error().empty()) out += "!" + parser.error();
    return out;
}

TEST(resp_result_does_not_depend_on_how_input_is_split) {
    // Contains CRLF and NUL inside a value, an empty array, an inline command,
    // a blank line and an empty argument.
    std::string input = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$5\r\na\r\nb";
    input.push_back('\0');
    input += "\r\n*0\r\nPING hello\r\n\r\n*2\r\n$3\r\nGET\r\n$0\r\n\r\n";
    std::string value = "a\r\nb";
    value.push_back('\0');
    const std::string expected = "[SET][k][" + value + "];[PING][hello];[GET][];";

    for (std::size_t step = 1; step <= input.size(); ++step) {
        RespParser parser;
        std::string seen;
        for (std::size_t i = 0; i < input.size(); i += step) {
            parser.input().append(std::string_view(input).substr(i, step));
            seen += drain(parser);
        }
        CHECK_EQ(seen, expected);
        CHECK_EQ(parser.consumedBytes(), std::uint64_t{input.size()});
    }
}

TEST(resp_rejects_malformed_input) {
    const auto parse = [](std::string_view input) {
        RespParser parser;
        parser.input().append(input);
        return drain(parser);
    };
    CHECK_EQ(parse("*x\r\n"), "!Protocol error: invalid multibulk length");
    CHECK_EQ(parse("*99999999\r\n"), "!Protocol error: invalid multibulk length");
    CHECK_EQ(parse("*1\r\n:1\r\n"), "!Protocol error: expected '$', got ':'");
    CHECK_EQ(parse("*1\r\n$-1\r\n"), "!Protocol error: invalid bulk length");
    CHECK_EQ(parse("*1\r\n$99999999999\r\n"), "!Protocol error: invalid bulk length");
    CHECK_EQ(parse("*1\r\n$1\r\nabc"), "!Protocol error: expected CRLF after bulk");
    CHECK_EQ(parse(std::string(70'000, 'a')), "!Protocol error: too big inline request");
    CHECK_EQ(parse("*" + std::string(70'000, '1')), "!Protocol error: too big line");
}

TEST(resp_survives_random_garbage) {
    mr::Random rng(99);
    constexpr std::string_view kAlphabet = "*$\r\n0123-x";
    for (int round = 0; round < 20'000; ++round) {
        RespParser parser;
        std::string input;
        for (std::uint64_t i = rng.below(40); i > 0; --i) input += kAlphabet[rng.below(kAlphabet.size())];
        parser.input().append(input);
        drain(parser);  // must terminate and stay inside the buffer (ASan)
        CHECK(parser.consumedBytes() <= input.size());
    }
}

TEST(resp_error_replies_stay_on_one_line) {
    mr::Buffer out;
    mr::ReplyWriter(out, false).error("ERR unknown 'a\r\n+OK'");
    CHECK_EQ(out.view(), "-ERR unknown 'a  +OK'\r\n");
}

TEST(resp_replies_use_the_types_of_the_chosen_version) {
    const auto write = [](bool resp3) {
        mr::Buffer out;
        mr::ReplyWriter reply(out, resp3);
        reply.map(1);
        reply.bulk("score");
        reply.number(1.5);
        reply.set(1);
        reply.null();
        reply.push(0);
        reply.text("hi");
        reply.nullArray();
        return std::string(out.view());
    };
    CHECK_EQ(write(false), "*2\r\n$5\r\nscore\r\n$3\r\n1.5\r\n*1\r\n$-1\r\n*0\r\n$2\r\nhi\r\n*-1\r\n");
    CHECK_EQ(write(true), "%1\r\n$5\r\nscore\r\n,1.5\r\n~1\r\n_\r\n>0\r\n=6\r\ntxt:hi\r\n_\r\n");
}

TEST(resp_limits_clients_that_have_not_logged_in) {
    const auto parse = [](std::string_view input) {
        RespParser parser;
        parser.allowLarge(false);
        parser.input().append(input);
        return drain(parser);
    };
    CHECK_EQ(parse("*2\r\n$4\r\nAUTH\r\n$1\r\nx\r\n"), "[AUTH][x];");
    CHECK_EQ(parse("*11\r\n"), "!Protocol error: unauthenticated multibulk length");
    CHECK_EQ(parse("*2\r\n$4\r\nAUTH\r\n$20000\r\n"), "!Protocol error: unauthenticated bulk length");
}
