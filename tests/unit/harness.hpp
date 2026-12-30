#pragma once

#include <sstream>
#include <string>
#include <vector>

#include "core/engine.hpp"

// An engine with a hand-driven clock and one client.
struct Harness {
    explicit Harness(mr::Config config = {}) : engine(std::move(config)) {
        engine.freezeClock(now);
        open(session);
    }

    // Splits on spaces and returns the raw reply.
    std::string run(const std::string& line) { return run(session, line); }
    std::string run(mr::Session& client, const std::string& line) {
        std::istringstream words(line);
        std::vector<std::string> parts;
        for (std::string word; words >> word;) parts.push_back(word);
        const std::vector<std::string_view> args(parts.begin(), parts.end());
        client.out.clear();
        engine.execute(client, args);
        return output(client);
    }

    void open(mr::Session& client) {
        client.id = nextId++;
        engine.open(client);
    }

    // What has been sent to a client since the last call.
    static std::string output(mr::Session& client) {
        std::string text(client.out.view());
        client.out.clear();
        return text;
    }

    void advance(std::int64_t millis) { engine.freezeClock(now += millis); }

    std::int64_t now = 1'700'000'000'000;
    std::uint64_t nextId = 1;
    mr::Session session;
    mr::Engine engine;
};
