#include <map>
#include <set>

#include "ds/dict.hpp"
#include "test.hpp"

using mr::Dict;

TEST(siphash_matches_reference_vector) {
    // SipHash-1-3, key 00..0f, from the reference implementation's vectors.
    CHECK_EQ(mr::siphash13("", 0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL), 0xabac0158050fc4dcULL);
}

TEST(dict_agrees_with_std_map_under_random_operations) {
    Dict<int> dict;
    std::map<std::string, int> model;
    mr::Random rng(42);
    for (int step = 0; step < 200'000; ++step) {
        // Drift between growing and shrinking to cross many resizes.
        const bool growing = (step / 20'000) % 2 == 0;
        const std::string key = "k" + std::to_string(rng.below(5'000));
        if (rng.below(10) < (growing ? 7u : 2u)) {
            dict.findOrInsert(key).first->value = step;
            model[key] = step;
        } else {
            CHECK_EQ(dict.erase(key), model.erase(key) > 0);
        }
        if (step % 1'000 == 0) {
            CHECK_EQ(dict.size(), model.size());
            for (const auto& [k, v] : model) {
                auto* entry = dict.find(k);
                CHECK(entry != nullptr && entry->value == v);
            }
        }
    }
    std::size_t seen = 0;
    dict.forEach([&](auto& entry) { seen += model.count(entry.key); });
    CHECK_EQ(seen, model.size());
}

TEST(dict_lookups_do_not_disturb_a_running_walk) {
    Dict<int> dict;
    // One entry more than fits, so that a resize has just begun.
    for (int i = 0; i < 1025; ++i) dict.findOrInsert(std::to_string(i));
    CHECK(dict.rehashing());
    std::set<std::string> seen;
    dict.forEach([&](auto& entry) {
        CHECK(seen.insert(entry.key).second);
        CHECK(dict.find(entry.key) == &entry);
    });
    CHECK_EQ(seen.size(), std::size_t{1025});
}

TEST(dict_entries_do_not_move_when_resizing) {
    Dict<int> dict;
    auto* first = dict.findOrInsert("first").first;
    for (int i = 0; i < 10'000; ++i) dict.findOrInsert(std::to_string(i));
    CHECK(dict.find("first") == first);
}

TEST(dict_shrinks_after_mass_deletion) {
    Dict<int> dict;
    for (int i = 0; i < 10'000; ++i) dict.findOrInsert(std::to_string(i));
    const std::size_t peak = dict.bucketCount();
    for (int i = 0; i < 9'990; ++i) dict.erase(std::to_string(i));
    dict.rehashStep(1'000'000);
    CHECK(dict.bucketCount() * 8 < peak);
    CHECK_EQ(dict.size(), std::size_t{10});
}

TEST(dict_erase_accepts_a_view_of_its_own_key) {
    Dict<int> dict;
    auto* entry = dict.findOrInsert("a key long enough to live on the heap").first;
    CHECK(dict.erase(entry->key));
    CHECK(dict.empty());
}

// The guarantee SCAN makes: keys present from start to end are all reported,
// whatever happens to the table size in between.
static void scanWhileResizing(int initial, int target) {
    Dict<int> dict;
    std::set<std::string> stable;
    for (int i = 0; i < 100; ++i) stable.insert("stable" + std::to_string(i));
    for (const auto& key : stable) dict.findOrInsert(key);
    for (int i = 0; i < initial; ++i) dict.findOrInsert("x" + std::to_string(i));

    int next = initial;
    std::set<std::string> seen;
    std::uint64_t cursor = 0;
    int calls = 0;
    do {
        cursor = dict.scan(cursor, [&](auto& entry) { seen.insert(entry.key); });
        for (int i = 0; i < 50 && next != target; ++i) {
            if (next < target)
                dict.findOrInsert("x" + std::to_string(next++));
            else
                dict.erase("x" + std::to_string(--next));
        }
    } while (cursor != 0 && ++calls < 1'000'000);
    CHECK_EQ(cursor, std::uint64_t{0});
    for (const auto& key : stable) CHECK(seen.count(key) == 1);
}

TEST(dict_scan_reports_every_key_while_growing) { scanWhileResizing(100, 20'000); }
TEST(dict_scan_reports_every_key_while_shrinking) { scanWhileResizing(20'000, 0); }

TEST(dict_random_entry_reaches_every_key) {
    Dict<int> dict;
    mr::Random rng(7);
    for (int i = 0; i < 100; ++i) dict.findOrInsert(std::to_string(i));
    std::set<std::string> seen;
    for (int i = 0; i < 10'000; ++i) seen.insert(dict.randomEntry(rng)->key);
    CHECK_EQ(seen.size(), std::size_t{100});
}
