#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mr {

// Strict decimal parsing: the whole input must be the canonical form of a
// signed 64-bit integer, so " 1", "+1", "01" and "-0" are all rejected.
std::optional<std::int64_t> parseInt(std::string_view text);

// Accepts anything std::from_chars does plus a leading '+'; never NaN.
std::optional<double> parseDouble(std::string_view text);

// Shortest text that parses back to exactly the same double.
std::string formatDouble(double value);

// INCRBYFLOAT works in extended precision and prints up to 17 decimals, so that
// 0.1 + 0.2 is 0.3 rather than 0.30000000000000004.
std::optional<long double> parseLongDouble(std::string_view text);
std::string formatLongDouble(long double value);

// "100", "64kb", "100mb", "2gb" (powers of 1024).
std::optional<std::uint64_t> parseMemory(std::string_view text);
std::string formatMemory(std::uint64_t bytes);

// The text in double quotes, with everything unprintable escaped.
std::string quoted(std::string_view text);

bool equalsIgnoreCase(std::string_view a, std::string_view b);
std::string toLower(std::string_view text);

// Glob matching with * ? [a-z] [^a-z] and backslash escapes.
bool globMatch(std::string_view pattern, std::string_view text);

}  // namespace mr
