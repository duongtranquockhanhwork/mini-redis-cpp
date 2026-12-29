#pragma once

// A test framework in one screen: TEST registers a function, CHECK records
// failures and carries on.

#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace test {

struct Case {
    std::string name;
    std::function<void()> body;
};

inline std::vector<Case>& cases() {
    static std::vector<Case> all;
    return all;
}

inline int failures = 0;

struct Registrar {
    Registrar(std::string name, std::function<void()> body) {
        cases().push_back({std::move(name), std::move(body)});
    }
};

template <class A, class B>
void checkEqual(const A& actual, const B& expected, const char* text, const char* file, int line) {
    if (actual == expected) return;
    ++failures;
    std::cerr << file << ":" << line << ": " << text << "\n  actual:   " << actual
              << "\n  expected: " << expected << "\n";
}

inline void check(bool ok, const char* text, const char* file, int line) {
    if (ok) return;
    ++failures;
    std::cerr << file << ":" << line << ": CHECK(" << text << ") failed\n";
}

}  // namespace test

#define TEST(name)                                                     \
    static void test_##name();                                         \
    static const test::Registrar registrar_##name(#name, test_##name); \
    static void test_##name()

#define CHECK(condition) test::check(static_cast<bool>(condition), #condition, __FILE__, __LINE__)
#define CHECK_EQ(actual, expected) \
    test::checkEqual(actual, expected, #actual " == " #expected, __FILE__, __LINE__)
