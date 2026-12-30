#include "commands/commands.hpp"

#include <cerrno>
#include <cmath>
#include <cstdlib>

namespace mr {

std::vector<CommandGroup> commandGroups() {
    return {
        {"generic", keyCommands()},
        {"string", stringCommands()},
        {"list", listCommands()},
        {"hash", hashCommands()},
        {"set", setCommands()},
        {"sorted-set", zsetCommands()},
        {"pubsub", pubsubCommands()},
        {"transactions", transactionCommands()},
        {"connection", connectionCommands()},
        {"replication", replicationCommands()},
        {"server", serverCommands()},
    };
}

bool toDeadline(Command& c, std::int64_t value, bool seconds, bool relative, std::int64_t& deadline) {
    deadline = value;
    if ((seconds && __builtin_mul_overflow(deadline, 1000, &deadline)) ||
        (relative && __builtin_add_overflow(deadline, c.db.now(), &deadline))) {
        return c.fail("ERR invalid expire time in '" + toLower(c.args[0]) + "' command");
    }
    return true;
}

bool isTtlOption(std::string_view option) {
    return option == "ex" || option == "px" || option == "exat" || option == "pxat";
}

bool parseTtlOption(Command& c, std::string_view option, std::string_view text,
                    std::optional<std::int64_t>& out) {
    std::int64_t value = 0;
    std::int64_t deadline = 0;
    if (!c.parse(text, value)) return false;
    if (value <= 0) return c.fail("ERR invalid expire time in '" + toLower(c.args[0]) + "' command");
    if (!toDeadline(c, value, option[0] == 'e', option.size() == 2, deadline)) return false;
    out = deadline;
    return true;
}

void applyDeadline(Command& c, std::string_view key, Keyspace::Entry& entry, std::int64_t deadline) {
    if (deadline <= c.db.now() && c.db.expiryMode() == ExpiryMode::Remove) {
        c.db.erase(key);
        c.logAs = {"DEL", std::string(key)};
    } else {
        c.db.setDeadline(entry, deadline);
        c.logAs = {"PEXPIREAT", std::string(key), std::to_string(deadline)};
    }
    c.changed(key);
}

bool parseTimeout(Command& c, std::string_view text, std::int64_t& millis) {
    const auto seconds = parseDouble(text);
    if (!seconds) return c.fail("ERR timeout is not a float or out of range");
    if (*seconds < 0) return c.fail("ERR timeout is negative");
    const double exact = std::ceil(*seconds * 1000);
    if (exact > 9e15) return c.fail("ERR timeout is out of range");
    millis = static_cast<std::int64_t>(exact);
    return true;
}

bool parseKeyCount(Command& c, std::size_t at, Args& keys) {
    const auto count = parseInt(c.args[at]);
    if (!count || *count <= 0) return c.fail("ERR numkeys should be greater than 0");
    if (*count > static_cast<std::int64_t>(c.args.size() - at - 1)) {
        return c.fail("ERR Number of keys can't be greater than number of args");
    }
    keys = c.args.subspan(at + 1, static_cast<std::size_t>(*count));
    return true;
}

bool ScanRequest::parse(Command& c, std::size_t cursorAt, bool allowType) {
    const std::string cursorText(c.args[cursorAt]);
    char* end = nullptr;
    errno = 0;
    cursor = std::strtoull(cursorText.c_str(), &end, 10);
    if (cursorText.empty() || *end != '\0' || errno != 0 || cursorText[0] == '-') {
        return c.fail("ERR invalid cursor");
    }
    for (std::size_t i = cursorAt + 1; i < c.args.size(); i += 2) {
        if (i + 1 >= c.args.size()) return c.syntaxError();
        const auto option = c.args[i];
        if (equalsIgnoreCase(option, "match")) {
            pattern = c.args[i + 1];
        } else if (allowType && equalsIgnoreCase(option, "type")) {
            type = toLower(c.args[i + 1]);
        } else if (equalsIgnoreCase(option, "count")) {
            if (!c.parse(c.args[i + 1], count)) return false;
            if (count < 1) return c.syntaxError();
        } else {
            return c.syntaxError();
        }
    }
    return true;
}

bool parseRandomCount(Command& c, std::string_view text, std::int64_t& count) {
    // With repeats allowed, a few bytes of request could ask for endless output.
    constexpr std::int64_t kMaxRepeats = 1'000'000;
    if (!c.parse(text, count)) return false;
    return count >= -kMaxRepeats || c.fail("ERR value is out of range");
}

void copyValue(const Object& from, Object& to) {
    if (const auto* text = from.get<std::string>()) {
        to.emplace<std::string>() = *text;
    } else if (const auto* list = from.get<List>()) {
        List& copy = to.emplace<List>();
        for (std::size_t i = 0; i < list->size(); ++i) copy.pushBack((*list)[i]);
    } else if (const auto* hash = from.get<Hash>()) {
        Hash& copy = to.emplace<Hash>();
        hash->forEach([&](std::string_view field, std::string_view value) { copy.set(field, value); });
    } else if (const auto* set = from.get<Set>()) {
        Set& copy = to.emplace<Set>();
        set->forEach([&](std::string_view member) { copy.add(member); });
    } else if (const auto* zset = from.get<ZSet>()) {
        ZSet& copy = to.emplace<ZSet>();
        zset->forEach([&](std::string_view member, double score) { copy.set(member, score); });
    }
}

}  // namespace mr
