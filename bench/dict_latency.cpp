// How long does the slowest single insert take while a table grows to N keys?
// Compares Dict (incremental resize) with std::unordered_map (all at once).

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "ds/dict.hpp"

namespace {

struct SeededHash {
    std::size_t operator()(const std::string& key) const { return mr::hashBytes(key); }
};

template <class Insert>
void measure(const char* name, std::size_t count, Insert insert) {
    using Clock = std::chrono::steady_clock;
    std::vector<double> micros(count);
    const auto begin = Clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        const std::string key = "key:" + std::to_string(i);
        const auto start = Clock::now();
        insert(key);
        micros[i] = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
    }
    const double total = std::chrono::duration<double>(Clock::now() - begin).count();
    std::sort(micros.begin(), micros.end());
    const auto at = [&](double q) {
        return micros[static_cast<std::size_t>(q * static_cast<double>(count - 1))];
    };
    std::printf("%-20s total %5.2f s   p50 %6.2f us   p99.99 %8.2f us   max %10.2f us\n", name, total,
                at(0.5), at(0.9999), micros.back());
}

}  // namespace

int main(int argc, char** argv) {
    const std::size_t count = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 4'000'000;
    std::printf("%zu inserts\n", count);
    {
        mr::Dict<int> dict;
        measure("Dict", count, [&](const std::string& key) { dict.findOrInsert(key); });
    }
    {
        std::unordered_map<std::string, int, SeededHash> map;
        measure("std::unordered_map", count, [&](const std::string& key) { map.try_emplace(key); });
    }
}
