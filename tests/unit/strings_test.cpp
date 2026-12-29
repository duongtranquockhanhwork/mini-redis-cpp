#include "util/strings.hpp"

#include <cmath>

#include "test.hpp"

using namespace mr;

TEST(parse_int_accepts_only_the_canonical_form) {
    CHECK_EQ(parseInt("0").value(), 0);
    CHECK_EQ(parseInt("-15").value(), -15);
    CHECK_EQ(parseInt("9223372036854775807").value(), INT64_MAX);
    CHECK_EQ(parseInt("-9223372036854775808").value(), INT64_MIN);
    for (const char* bad : {"", "-", "+1", " 1", "1 ", "01", "-0", "1.0", "0x1", "9223372036854775808"}) {
        CHECK(!parseInt(bad));
    }
}

TEST(parse_double_handles_signs_and_infinity) {
    CHECK_EQ(parseDouble("+1.5").value(), 1.5);
    CHECK_EQ(parseDouble("-2e3").value(), -2000.0);
    CHECK(std::isinf(parseDouble("+inf").value()));
    for (const char* bad : {"", "+", "+-1", "nan", "1x", " 1"}) CHECK(!parseDouble(bad));
}

TEST(format_double_round_trips) {
    CHECK_EQ(formatDouble(3), "3");
    CHECK_EQ(formatDouble(-0.5), "-0.5");
    CHECK_EQ(formatDouble(INFINITY), "inf");
    for (const double value : {0.1, 1e300, -1e-300, 123456789.125, 1.0 / 3}) {
        CHECK_EQ(parseDouble(formatDouble(value)).value(), value);
    }
}

TEST(parse_memory_units) {
    CHECK_EQ(parseMemory("100").value(), std::uint64_t{100});
    CHECK_EQ(parseMemory("64KB").value(), std::uint64_t{65536});
    CHECK_EQ(parseMemory("2gb").value(), std::uint64_t{2147483648});
    for (const char* bad : {"", "mb", "1tb", "-1", "99999999999gb"}) CHECK(!parseMemory(bad));
}

TEST(glob_patterns) {
    CHECK(globMatch("*", ""));
    CHECK(globMatch("user:*:name", "user:42:name"));
    CHECK(globMatch("h?llo", "hello"));
    CHECK(globMatch("h[ae]llo", "hallo"));
    CHECK(!globMatch("h[^e]llo", "hello"));
    CHECK(globMatch("[a-c]x", "bx"));
    CHECK(globMatch("a\\*b", "a*b"));
    CHECK(!globMatch("a\\*b", "axb"));
    CHECK(!globMatch("abc", "abcd"));
    CHECK(!globMatch("", "a"));
    CHECK(globMatch("*ab*cd", "xabyabzcd"));
}

TEST(glob_is_not_exponential) {
    std::string pattern;
    for (int i = 0; i < 40; ++i) pattern += "*a";
    CHECK(!globMatch(pattern + "b", std::string(2'000, 'a')));
}
