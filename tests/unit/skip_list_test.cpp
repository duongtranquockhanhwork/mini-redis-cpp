#include <algorithm>
#include <map>
#include <memory>
#include <set>

#include "ds/zset.hpp"
#include "test.hpp"

// Compares every query the skip list supports with a sorted std::set.
TEST(zset_agrees_with_std_set_under_random_operations) {
    mr::ZSet zset;
    std::set<std::pair<double, std::string>> model;
    std::map<std::string, double> scores;
    mr::Random rng(11);

    for (int step = 0; step < 20'000; ++step) {
        const std::string member = "m" + std::to_string(rng.below(400));
        const auto old = scores.find(member);
        if (rng.below(3) > 0) {
            // Few distinct scores, so ties broken by member are common.
            const double score = static_cast<double>(rng.below(50));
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
        if (step % 200 != 0) continue;

        std::size_t index = 0;
        const mr::SkipList::Node* previous = nullptr;
        auto* node = zset.order().at(0);
        for (const auto& [score, name] : model) {
            CHECK(node != nullptr && node->score == score && node->member == name);
            if (node == nullptr) return;
            CHECK(node->prev == previous);
            CHECK(zset.order().at(index) == node);
            CHECK_EQ(*zset.rank(name), index);
            previous = node;
            node = node->next();
            ++index;
        }
        CHECK(node == nullptr);
        CHECK(zset.order().at(index) == nullptr);

        const double low = static_cast<double>(rng.below(50));
        const double high = low + static_cast<double>(rng.below(20));
        for (const bool exclusive : {false, true}) {
            const mr::ScoreRange range{low, high, exclusive, exclusive};
            const auto expected = std::count_if(model.begin(), model.end(),
                                                [&](const auto& item) { return range.contains(item.first); });
            const std::size_t below = zset.order().countBelow(range);
            const std::size_t upTo = zset.order().countUpTo(range);
            CHECK_EQ(static_cast<long>(std::max(upTo, below) - below), static_cast<long>(expected));
        }
    }
}
