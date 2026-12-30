#include "util/strings.hpp"

#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace mr {
namespace {

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }

// Matches one character of text against the pattern element starting at p and
// reports how long that element is.
bool matchOne(std::string_view pattern, std::size_t p, char c, std::size_t& length) {
    const auto byte = [](char x) { return static_cast<unsigned char>(x); };
    if (pattern[p] == '?') {
        length = 1;
        return true;
    }
    if (pattern[p] == '\\' && p + 1 < pattern.size()) {
        length = 2;
        return pattern[p + 1] == c;
    }
    if (pattern[p] != '[') {
        length = 1;
        return pattern[p] == c;
    }
    std::size_t i = p + 1;
    const bool negate = i < pattern.size() && pattern[i] == '^';
    if (negate) ++i;
    bool found = false;
    while (i < pattern.size() && pattern[i] != ']') {
        if (pattern[i] == '\\' && i + 1 < pattern.size()) {
            found |= pattern[++i] == c;
            ++i;
        } else if (i + 2 < pattern.size() && pattern[i + 1] == '-') {
            auto from = byte(pattern[i]);
            auto to = byte(pattern[i + 2]);
            if (from > to) std::swap(from, to);
            found |= byte(c) >= from && byte(c) <= to;
            i += 3;
        } else {
            found |= pattern[i] == c;
            ++i;
        }
    }
    length = (i < pattern.size() ? i + 1 : i) - p;
    return found != negate;
}

}  // namespace

std::optional<std::int64_t> parseInt(std::string_view text) {
    if (text == "0") return 0;
    const std::string_view digits = text.starts_with('-') ? text.substr(1) : text;
    if (digits.empty() || digits.front() < '1' || digits.front() > '9') return std::nullopt;
    std::int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

std::optional<double> parseDouble(std::string_view text) {
    if (text.starts_with('+')) {
        text.remove_prefix(1);
        if (text.starts_with('-')) return std::nullopt;
    }
    double value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || std::isnan(value)) {
        return std::nullopt;
    }
    return value;
}

std::string formatDouble(double value) {
    if (std::isinf(value)) return value > 0 ? "inf" : "-inf";
    // Whole numbers print without an exponent while they are exact.
    constexpr double kExact = 9007199254740992.0;  // 2^53
    if (value == std::trunc(value) && std::fabs(value) < kExact) {
        if (value == 0 && std::signbit(value)) return "-0";
        return std::to_string(static_cast<std::int64_t>(value));
    }
    std::array<char, 32> out{};
    const auto [end, error] = std::to_chars(out.data(), out.data() + out.size(), value);
    return {out.data(), error == std::errc{} ? end : out.data()};
}

std::optional<long double> parseLongDouble(std::string_view text) {
    // strtold skips leading spaces and stops at a NUL byte; neither is a number.
    if (text.empty() || text.size() > 5000 || std::isspace(static_cast<unsigned char>(text.front()))) {
        return std::nullopt;
    }
    const std::string copy(text);
    char* end = nullptr;
    errno = 0;
    const long double value = std::strtold(copy.c_str(), &end);
    if (end != copy.c_str() + copy.size() || errno == ERANGE || std::isnan(value)) return std::nullopt;
    return value;
}

std::string formatLongDouble(long double value) {
    std::array<char, 5120> out{};
    const int length = std::snprintf(out.data(), out.size(), "%.17Lf", value);
    std::string_view text(out.data(), static_cast<std::size_t>(length));
    if (text.find('.') != std::string_view::npos) {
        while (text.ends_with('0')) text.remove_suffix(1);
        if (text.ends_with('.')) text.remove_suffix(1);
    }
    return std::string(text == "-0" ? "0" : text);
}

std::optional<std::uint64_t> parseMemory(std::string_view text) {
    std::uint64_t value = 0;
    const char* last = text.data() + text.size();
    const auto [end, error] = std::from_chars(text.data(), last, value);
    if (error != std::errc{}) return std::nullopt;
    const std::string unit = toLower({end, static_cast<std::size_t>(last - end)});
    unsigned shift = 0;
    if (unit == "kb" || unit == "k")
        shift = 10;
    else if (unit == "mb" || unit == "m")
        shift = 20;
    else if (unit == "gb" || unit == "g")
        shift = 30;
    else if (!unit.empty() && unit != "b")
        return std::nullopt;
    if (value > (UINT64_MAX >> shift)) return std::nullopt;
    return value << shift;
}

std::string formatMemory(std::uint64_t bytes) {
    constexpr std::array<const char*, 5> kUnits{"B", "K", "M", "G", "T"};
    double value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1024 && unit + 1 < kUnits.size()) {
        value /= 1024;
        ++unit;
    }
    std::array<char, 32> out{};
    std::snprintf(out.data(), out.size(), unit == 0 ? "%.0f%s" : "%.2f%s", value, kUnits[unit]);
    return out.data();
}

std::string quoted(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\a': out += "\\a"; break;
            case '\b': out += "\\b"; break;
            default:
                if (c >= ' ' && c <= '~') {
                    out += c;
                } else {
                    constexpr const char* kHex = "0123456789abcdef";
                    const auto byte = static_cast<unsigned char>(c);
                    out.append("\\x").append(1, kHex[byte >> 4]).append(1, kHex[byte & 15]);
                }
        }
    }
    return out += '"';
}

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}

std::string toLower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = lower(c);
    return out;
}

// Iterative with a single backtrack point. Only the most recent '*' ever needs
// revisiting, so the worst case is O(pattern * text); the textbook recursive
// version is exponential on patterns such as "*a*a*a*a*b".
bool globMatch(std::string_view pattern, std::string_view text) {
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t starP = std::string_view::npos;
    std::size_t starT = 0;
    while (t < text.size()) {
        std::size_t length = 0;
        if (p < pattern.size() && pattern[p] == '*') {
            starP = p++;
            starT = t;
        } else if (p < pattern.size() && matchOne(pattern, p, text[t], length)) {
            p += length;
            ++t;
        } else if (starP != std::string_view::npos) {
            p = starP + 1;
            t = ++starT;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

}  // namespace mr
