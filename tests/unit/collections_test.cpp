#include <algorithm>
#include <map>
#include <set>

#include "ds/hash.hpp"
#include "ds/set.hpp"
#include "ds/zset.hpp"
#include "test.hpp"

// Small collections are stored in one packed block and larger ones in tables.
// Every test here runs with few different members, so that a collection stays
// small, and with many, so that it changes over halfway.
constexpr std::uint64_t kSizes[] = {40, 600};

static std::string memberName(mr::Random& rng, std::uint64_t variety) {
    // Once in a while one that is too long for the packed form.
    if (variety > 100 && rng.below(5'000) == 0) return std::string(100, 'x');
    return "m" + std::to_string(rng.below(variety));
}

TEST(hash_agrees_with_std_map) {
    for (const auto variety : kSizes) {
        mr::Hash hash;
        std::map<std::string, std::string, std::less<>> model;
        mr::Random rng(variety);
        for (int step = 0; step < 20'000; ++step) {
            const std::string field = memberName(rng, variety);
            if (rng.below(3) > 0) {
                const std::string value(rng.below(65), static_cast<char>('a' + rng.below(26)));
                CHECK_EQ(hash.set(field, value), model.find(field) == model.end());
                model[field] = value;
            } else {
                CHECK_EQ(hash.erase(field), model.erase(field) > 0);
            }
            CHECK_EQ(hash.size(), model.size());
            const auto found = model.find(field);
            CHECK(hash.get(field) ==
                  (found == model.end() ? std::nullopt : std::optional<std::string_view>(found->second)));
            if (step % 100 != 0) continue;
            std::map<std::string, std::string, std::less<>> seen;
            hash.forEach([&](std::string_view f, std::string_view v) { seen.emplace(f, v); });
            CHECK(seen == model);
            if (!hash.empty()) CHECK(model.contains(hash.random(rng).first));
        }
        CHECK_EQ(hash.table() != nullptr, variety > mr::Hash::kMaxPacked);
    }
}

TEST(set_agrees_with_std_set) {
    for (const auto variety : kSizes) {
        mr::Set set;
        std::set<std::string, std::less<>> model;
        mr::Random rng(variety);
        for (int step = 0; step < 20'000; ++step) {
            const std::string member = memberName(rng, variety);
            CHECK_EQ(set.contains(member), model.contains(member));
            if (rng.below(3) > 0) {
                CHECK_EQ(set.add(member), model.insert(member).second);
            } else {
                CHECK_EQ(set.erase(member), model.erase(member) > 0);
            }
            CHECK_EQ(set.size(), model.size());
            if (step % 100 != 0) continue;
            std::set<std::string, std::less<>> seen;
            std::uint64_t cursor = 0;
            do {
                cursor = set.scan(cursor, [&](std::string_view m) { seen.emplace(m); });
            } while (cursor != 0);
            CHECK(seen == model);
            if (!set.empty()) CHECK(model.contains(set.random(rng)));
        }
        CHECK_EQ(set.table() != nullptr, variety > mr::Set::kMaxPacked);
    }
}

// Compares everything a sorted set can answer with a sorted std::set.
TEST(zset_agrees_with_std_set) {
    for (const auto variety : kSizes) {
        mr::ZSet zset;
        std::set<std::pair<double, std::string>> model;
        std::map<std::string, double> scores;
        mr::Random rng(variety);
        for (int step = 0; step < 20'000; ++step) {
            const std::string member = memberName(rng, variety);
            const auto old = scores.find(member);
            if (rng.below(3) > 0) {
                // Few distinct scores, so ties broken by member are common.
                const double score = static_cast<double>(rng.below(50)) - 20.5;
                CHECK_EQ(zset.set(member, score), old == scores.end());
                if (old != scores.end()) model.erase({old->second, member});
                model.insert({score, member});
                scores[member] = score;
            } else {
                CHECK_EQ(zset.erase(member), old != scores.end());
                if (old != scores.end()) {
                    model.erase({old->second, member});
                    scores.erase(old);
                }
            }
            CHECK_EQ(zset.size(), model.size());
            if (step % 100 != 0 || model.empty()) continue;

            std::vector<std::pair<double, std::string>> sorted(model.begin(), model.end());
            const std::size_t first = rng.below(sorted.size());
            CHECK_EQ(*zset.rank(sorted[first].second), first);
            CHECK(zset.score(sorted[first].second) == sorted[first].first);
            CHECK(!zset.rank("nobody"));

            for (const bool reverse : {false, true}) {
                const std::size_t count = rng.below((reverse ? first + 1 : sorted.size() - first) + 1);
                std::size_t at = first;
                std::size_t visited = 0;
                zset.visit(first, count, reverse, [&](std::string_view m, double s) {
                    CHECK(sorted[at].first == s && sorted[at].second == m);
                    reverse ? --at : ++at;
                    ++visited;
                });
                CHECK_EQ(visited, count);
            }

            const double limit = static_cast<double>(rng.below(50)) - 20.5;
            const auto below =
                std::count_if(sorted.begin(), sorted.end(), [&](const auto& m) { return m.first < limit; });
            CHECK_EQ(zset.countWhile([&](std::string_view, double s) { return s < limit; }),
                     static_cast<std::size_t>(below));

            if (step % 2'000 == 0) {
                const std::size_t count = rng.below(sorted.size() - first + 1);
                zset.eraseRange(first, count);
                for (std::size_t i = first; i < first + count; ++i) {
                    model.erase(sorted[i]);
                    scores.erase(sorted[i].second);
                }
                CHECK_EQ(zset.size(), model.size());
            }
        }
        CHECK_EQ(zset.isPacked(), variety <= mr::ZSet::kMaxPacked);
    }
}

TEST(packed_accepts_views_of_its_own_items) {
    mr::Packed list;
    for (const char* item : {"alpha", "", "gamma"}) list.append(item);
    for (int i = 0; i < 100; ++i) list.append(list[0]);  // reallocates several times
    CHECK_EQ(list.count(), std::size_t{103});
    CHECK_EQ(list[list.skip(0, 102)], "alpha");
    list.replace(0, list[list.next(0)]);
    CHECK_EQ(list[0], "");
    CHECK_EQ(list.find("gamma", 2), list.skip(0, 2));
    CHECK_EQ(list.find("gamma", 3), mr::Packed::npos);
}
