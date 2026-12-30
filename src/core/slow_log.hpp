#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "core/session.hpp"

namespace mr {

// The latest commands that took long. One thread runs everything, so a slow
// command delays every client; this shows which one it was.
class SlowLog {
public:
    struct Item {
        std::uint64_t id;
        std::int64_t unixSeconds;
        std::int64_t micros;
        std::vector<std::string> args;
        std::string address;
        std::string clientName;
    };

    void add(std::int64_t unixSeconds, std::int64_t micros, Args args, const Session& session) {
        items_.push_front({nextId_++, unixSeconds, micros, shorten(args), session.address, session.name});
    }
    void trim(std::size_t limit) {
        while (items_.size() > limit) items_.pop_back();
    }
    void clear() { items_.clear(); }
    const std::deque<Item>& newestFirst() const { return items_; }

private:
    // A slow command is often a huge one; keep only enough to recognise it.
    static std::vector<std::string> shorten(Args args) {
        constexpr std::size_t kMaxArgs = 32;
        constexpr std::size_t kMaxLength = 128;
        std::vector<std::string> out;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i == kMaxArgs - 1 && args.size() > kMaxArgs) {
                out.push_back("... (" + std::to_string(args.size() - i) + " more arguments)");
                break;
            }
            std::string text(args[i].substr(0, kMaxLength));
            if (args[i].size() > kMaxLength) {
                text += "... (" + std::to_string(args[i].size() - kMaxLength) + " more bytes)";
            }
            out.push_back(std::move(text));
        }
        return out;
    }

    std::deque<Item> items_;
    std::uint64_t nextId_ = 0;
};

}  // namespace mr
