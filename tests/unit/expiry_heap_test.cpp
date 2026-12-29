#include <map>

#include "core/expiry_heap.hpp"
#include "test.hpp"

TEST(expiry_heap_top_is_always_the_earliest_deadline) {
    mr::Dict<mr::Object> dict;
    mr::ExpiryHeap heap;
    std::map<std::string, std::int64_t> model;
    mr::Random rng(5);
    for (int step = 0; step < 50'000; ++step) {
        const std::string key = std::to_string(rng.below(300));
        auto& entry = *dict.findOrInsert(key).first;
        if (rng.below(3) > 0) {
            const auto deadline = static_cast<std::int64_t>(rng.below(1'000));
            heap.set(entry, deadline);
            model[key] = deadline;
        } else {
            CHECK_EQ(heap.remove(entry), model.erase(key) > 0);
        }
        CHECK_EQ(heap.size(), model.size());
        if (model.empty()) continue;
        std::int64_t earliest = INT64_MAX;
        for (const auto& [k, deadline] : model) earliest = std::min(earliest, deadline);
        CHECK_EQ(heap.top().deadline, earliest);
        const auto it = model.find(key);
        CHECK(heap.deadline(entry) == (it == model.end() ? std::nullopt : std::optional(it->second)));
    }
}
