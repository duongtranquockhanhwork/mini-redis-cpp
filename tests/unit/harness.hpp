#pragma once

#include <sstream>
#include <string>
#include <vector>

#include "core/engine.hpp"

// An engine with a hand-driven clock and one client.
struct Harness {
    explicit Harness(mr::Config config = {}) : engine(std::move(config)) { engine.freezeClock(now); }

    // Splits on spaces and returns the raw reply.
    std::string run(const std::string& line) {
        std::istringstream words(line);
        std::vector<std::string> parts;
        for (std::string word; words >> word;) parts.push_back(word);
        const std::vector<std::string_view> args(parts.begin(), parts.end());
        session.out.clear();
        engine.execute(session, args);
        return std::string(session.out.view());
    }

    void advance(std::int64_t millis) { engine.freezeClock(now += millis); }

    std::int64_t now = 1'700'000'000'000;
    mr::Session session;
    mr::Engine engine;
};
