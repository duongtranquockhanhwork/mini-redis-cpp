#pragma once

#include <algorithm>
#include <string_view>
#include <vector>

#include "core/session.hpp"
#include "ds/dict.hpp"

namespace mr {

// Which sessions are interested in a name: a watched key, or a key that a
// blocked client waits for. Sessions are kept in the order they were added.
class SessionIndex {
public:
    bool empty() const { return index_.empty(); }

    void add(std::string_view name, Session& session) {
        index_.findOrInsert(name).first->value.push_back(&session);
    }

    void remove(std::string_view name, Session& session) {
        auto* entry = index_.find(name);
        if (entry == nullptr) return;
        std::erase(entry->value, &session);
        if (entry->value.empty()) index_.erase(entry->key);
    }

    // nullptr if nobody is interested.
    const std::vector<Session*>* find(std::string_view name) {
        auto* entry = index_.find(name);
        return entry ? &entry->value : nullptr;
    }

    // f(name, sessions) must not modify the index.
    template <class F>
    void forEach(F&& f) const {
        index_.forEach([&](const auto& entry) { f(std::string_view(entry.key), entry.value); });
    }

private:
    Dict<std::vector<Session*>> index_;
};

}  // namespace mr
