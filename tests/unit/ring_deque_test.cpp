#include <deque>

#include "ds/ring_deque.hpp"
#include "test.hpp"
#include "util/random.hpp"

TEST(ring_deque_agrees_with_std_deque) {
    mr::RingDeque<std::string> ring;
    std::deque<std::string> model;
    mr::Random rng(3);
    for (int step = 0; step < 50'000; ++step) {
        const std::string value = std::to_string(step);
        switch (rng.below((step / 5'000) % 2 ? 6 : 4)) {
            case 0:
            case 2:
                ring.pushBack(value);
                model.push_back(value);
                break;
            case 1:
                ring.pushFront(value);
                model.push_front(value);
                break;
            case 3:
            case 4:
                if (!model.empty()) {
                    CHECK_EQ(ring.popFront(), model.front());
                    model.pop_front();
                }
                break;
            default:
                if (!model.empty()) {
                    CHECK_EQ(ring.popBack(), model.back());
                    model.pop_back();
                }
        }
        CHECK_EQ(ring.size(), model.size());
        if (step % 500 == 0) {
            for (std::size_t i = 0; i < model.size(); ++i) CHECK_EQ(ring[i], model[i]);
        }
    }
}

static std::string join(const mr::RingDeque<std::string>& ring) {
    std::string out;
    for (std::size_t i = 0; i < ring.size(); ++i) out += ring[i];
    return out;
}

TEST(ring_deque_removes_from_either_end) {
    const auto isX = [](const std::string& s) { return s == "x"; };
    const auto make = [] {
        mr::RingDeque<std::string> ring;
        for (const char c : std::string("xaxbx")) ring.pushBack(std::string(1, c));
        return ring;
    };
    auto a = make();
    CHECK_EQ(a.removeIf(isX, 2, false), std::size_t{2});
    CHECK_EQ(join(a), "abx");
    auto b = make();
    CHECK_EQ(b.removeIf(isX, 2, true), std::size_t{2});
    CHECK_EQ(join(b), "xab");
    auto c = make();
    c.keepRange(1, 3);
    CHECK_EQ(join(c), "axb");
}
