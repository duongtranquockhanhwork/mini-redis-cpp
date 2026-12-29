#include "commands/commands.hpp"

namespace mr {
namespace {

void push(Command& c, bool front, bool onlyIfExists) {
    List* list = nullptr;
    if (!c.fetch(c.args[1], list)) return;
    if (list == nullptr && onlyIfExists) return reply::integer(c.out, 0);
    if (list == nullptr) list = c.fetchOrCreate<List>(c.args[1]);
    for (const auto value : c.args.subspan(2)) {
        front ? list->pushFront(std::string(value)) : list->pushBack(std::string(value));
    }
    c.changed = true;
    reply::integer(c.out, static_cast<std::int64_t>(list->size()));
}

void lpush(Command& c) { push(c, true, false); }
void rpush(Command& c) { push(c, false, false); }
void lpushx(Command& c) { push(c, true, true); }
void rpushx(Command& c) { push(c, false, true); }

void pop(Command& c, bool front) {
    if (c.args.size() > 3) {
        c.fail("ERR wrong number of arguments for '" + toLower(c.args[0]) + "' command");
        return;
    }
    const bool withCount = c.args.size() == 3;
    std::int64_t count = 1;
    if (withCount) {
        const auto parsed = parseInt(c.args[2]);
        if (!parsed || *parsed < 0) {
            c.fail("ERR value is out of range, must be positive");
            return;
        }
        count = *parsed;
    }
    List* list = nullptr;
    if (!c.fetch(c.args[1], list)) return;
    if (list == nullptr) return withCount ? reply::nullArray(c.out) : reply::null(c.out);

    const std::size_t take = std::min(static_cast<std::size_t>(count), list->size());
    if (withCount) reply::array(c.out, take);
    for (std::size_t i = 0; i < take; ++i) reply::bulk(c.out, front ? list->popFront() : list->popBack());
    c.changed = take > 0;
    c.eraseIfEmpty(c.args[1], *list);
}

void lpop(Command& c) { pop(c, true); }
void rpop(Command& c) { pop(c, false); }

void llen(Command& c) {
    List* list = nullptr;
    if (c.fetch(c.args[1], list)) reply::integer(c.out, list ? static_cast<std::int64_t>(list->size()) : 0);
}

void lrange(Command& c) {
    std::int64_t start = 0;
    std::int64_t stop = 0;
    List* list = nullptr;
    if (!c.parse(c.args[2], start) || !c.parse(c.args[3], stop) || !c.fetch(c.args[1], list)) return;
    const IndexRange range = resolveRange(start, stop, list ? list->size() : 0);
    reply::array(c.out, range.count());
    for (std::size_t i = range.first; i < range.last; ++i) reply::bulk(c.out, (*list)[i]);
}

// Resolves a possibly negative index to an element, or nullptr.
std::string* element(List& list, std::int64_t index) {
    if (index < 0) index += static_cast<std::int64_t>(list.size());
    if (index < 0 || index >= static_cast<std::int64_t>(list.size())) return nullptr;
    return &list[static_cast<std::size_t>(index)];
}

void lindex(Command& c) {
    std::int64_t index = 0;
    List* list = nullptr;
    if (!c.fetch(c.args[1], list)) return;
    if (list == nullptr) return reply::null(c.out);
    if (!c.parse(c.args[2], index)) return;
    const std::string* value = element(*list, index);
    value ? reply::bulk(c.out, *value) : reply::null(c.out);
}

void lset(Command& c) {
    std::int64_t index = 0;
    List* list = nullptr;
    if (!c.fetch(c.args[1], list)) return;
    if (list == nullptr) return void(c.fail("ERR no such key"));
    if (!c.parse(c.args[2], index)) return;
    std::string* value = element(*list, index);
    if (value == nullptr) return void(c.fail("ERR index out of range"));
    *value = c.args[3];
    c.changed = true;
    reply::ok(c.out);
}

void ltrim(Command& c) {
    std::int64_t start = 0;
    std::int64_t stop = 0;
    List* list = nullptr;
    if (!c.parse(c.args[2], start) || !c.parse(c.args[3], stop) || !c.fetch(c.args[1], list)) return;
    if (list) {
        const IndexRange range = resolveRange(start, stop, list->size());
        c.changed = range.count() != list->size();
        list->keepRange(range.first, range.count());
        c.eraseIfEmpty(c.args[1], *list);
    }
    reply::ok(c.out);
}

// LREM key count value: count > 0 from the head, < 0 from the tail, 0 all.
void lrem(Command& c) {
    std::int64_t count = 0;
    List* list = nullptr;
    if (!c.parse(c.args[2], count) || !c.fetch(c.args[1], list)) return;
    if (list == nullptr) return reply::integer(c.out, 0);
    const std::size_t limit = count == 0  ? SIZE_MAX
                              : count > 0 ? static_cast<std::size_t>(count)
                                          : std::size_t{0} - static_cast<std::size_t>(count);
    const auto matches = [&](const std::string& value) { return value == c.args[3]; };
    const std::size_t removed = list->removeIf(matches, limit, count < 0);
    c.changed = removed > 0;
    c.eraseIfEmpty(c.args[1], *list);
    reply::integer(c.out, static_cast<std::int64_t>(removed));
}

constexpr unsigned kStore = kWrite | kGrows;
constexpr CommandSpec kSpecs[] = {
    {"lpush", -3, kStore, lpush},   {"rpush", -3, kStore, rpush}, {"lpushx", -3, kStore, lpushx},
    {"rpushx", -3, kStore, rpushx}, {"lpop", -2, kWrite, lpop},   {"rpop", -2, kWrite, rpop},
    {"llen", 2, kRead, llen},       {"lrange", 4, kRead, lrange}, {"lindex", 3, kRead, lindex},
    {"lset", 4, kStore, lset},      {"ltrim", 4, kWrite, ltrim},  {"lrem", 4, kWrite, lrem},
};

}  // namespace

std::span<const CommandSpec> listCommands() { return kSpecs; }

}  // namespace mr
