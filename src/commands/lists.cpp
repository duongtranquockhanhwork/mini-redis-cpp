#include "commands/commands.hpp"

namespace mr {
namespace {

void push(Command& c, bool front, bool onlyIfExists) {
    List* list = nullptr;
    if (!c.fetch(c.args[1], list)) return;
    if (list == nullptr && onlyIfExists) return c.reply.integer(0);
    if (list == nullptr) list = c.fetchOrCreate<List>(c.args[1]);
    for (const auto value : c.args.subspan(2)) {
        front ? list->pushFront(std::string(value)) : list->pushBack(std::string(value));
    }
    c.changed(c.args[1]);
    c.reply.integer(list->size());
}

void lpush(Command& c) { push(c, true, false); }
void rpush(Command& c) { push(c, false, false); }
void lpushx(Command& c) { push(c, true, true); }
void rpushx(Command& c) { push(c, false, true); }

std::string take(List& list, bool front) { return front ? list.popFront() : list.popBack(); }

void pop(Command& c, bool front) {
    if (c.args.size() > 3) return void(c.wrongArity());
    const bool withCount = c.args.size() == 3;
    std::int64_t count = 1;
    if (withCount && !c.parsePositive(c.args[2], count)) return;
    List* list = nullptr;
    if (!c.fetch(c.args[1], list)) return;
    if (list == nullptr) return withCount ? c.reply.nullArray() : c.reply.null();

    const std::size_t taken = std::min(static_cast<std::size_t>(count), list->size());
    if (withCount) c.reply.array(taken);
    for (std::size_t i = 0; i < taken; ++i) c.reply.bulk(take(*list, front));
    if (taken > 0) c.changed(c.args[1]);
    c.eraseIfEmpty(c.args[1], *list);
}

void lpop(Command& c) { pop(c, true); }
void rpop(Command& c) { pop(c, false); }

void blockingPop(Command& c, bool front) {
    const Args keys = c.args.subspan(1, c.args.size() - 2);
    std::int64_t timeout = 0;
    if (!parseTimeout(c, c.args.back(), timeout)) return;
    for (const auto key : keys) {
        List* list = nullptr;
        if (!c.fetchOrWait(key, list)) return;
        if (list == nullptr) continue;
        c.reply.array(2);
        c.reply.bulk(key);
        c.reply.bulk(take(*list, front));
        c.logAs = {front ? "LPOP" : "RPOP", std::string(key)};
        c.changed(key);
        c.eraseIfEmpty(key, *list);
        return;
    }
    c.waitFor(keys, timeout);
}

void blpop(Command& c) { blockingPop(c, true); }
void brpop(Command& c) { blockingPop(c, false); }

// Moves an element from one list to another, or within one. Returns false if
// the source is empty.
bool move(Command& c, bool fromLeft, bool toLeft) {
    const auto from = c.args[1];
    const auto to = c.args[2];
    List* source = nullptr;
    List* target = nullptr;
    if (!c.fetchOrWait(from, source)) return true;
    if (source == nullptr) return false;
    if (!c.fetch(to, target)) return true;
    if (target == nullptr) target = c.fetchOrCreate<List>(to);
    std::string value = take(*source, fromLeft);
    c.reply.bulk(value);
    toLeft ? target->pushFront(std::move(value)) : target->pushBack(std::move(value));
    c.changed(from);
    if (from != to) c.changed(to);
    c.eraseIfEmpty(from, *source);
    return true;
}

bool parseSide(Command& c, std::string_view text, bool& left) {
    left = equalsIgnoreCase(text, "left");
    return left || equalsIgnoreCase(text, "right") || c.syntaxError();
}

void moveOrWait(Command& c, bool fromLeft, bool toLeft) {
    std::int64_t timeout = 0;
    if (!parseTimeout(c, c.args.back(), timeout) || move(c, fromLeft, toLeft)) return;
    if (!c.mayWait && !c.retrying) return c.reply.null();  // inside a transaction
    c.waitFor(c.args.subspan(1, 1), timeout);
}

void lmove(Command& c) {
    bool from = false, to = false;
    if (!parseSide(c, c.args[3], from) || !parseSide(c, c.args[4], to)) return;
    if (!move(c, from, to)) c.reply.null();
}

void blmove(Command& c) {
    bool from = false, to = false;
    if (!parseSide(c, c.args[3], from) || !parseSide(c, c.args[4], to)) return;
    moveOrWait(c, from, to);
    c.logAs = {"LMOVE"};
    for (const auto arg : c.args.subspan(1, 4)) c.logAs.emplace_back(arg);
}

void rpoplpush(Command& c) {
    if (!move(c, false, true)) c.reply.null();
}

void brpoplpush(Command& c) {
    moveOrWait(c, false, true);
    c.logAs = {"RPOPLPUSH", std::string(c.args[1]), std::string(c.args[2])};
}

void llen(Command& c) {
    List* list = nullptr;
    if (c.fetch(c.args[1], list)) c.reply.integer(list ? list->size() : 0);
}

void lrange(Command& c) {
    std::int64_t start = 0;
    std::int64_t stop = 0;
    List* list = nullptr;
    if (!c.parse(c.args[2], start) || !c.parse(c.args[3], stop) || !c.fetch(c.args[1], list)) return;
    const IndexRange range = resolveRange(start, stop, list ? list->size() : 0);
    c.reply.array(range.count());
    for (std::size_t i = range.first; i < range.last; ++i) c.reply.bulk((*list)[i]);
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
    if (list == nullptr) return c.reply.null();
    if (!c.parse(c.args[2], index)) return;
    const std::string* value = element(*list, index);
    value ? c.reply.bulk(*value) : c.reply.null();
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
    c.changed(c.args[1]);
    c.reply.ok();
}

void linsert(Command& c) {
    const bool before = equalsIgnoreCase(c.args[2], "before");
    if (!before && !equalsIgnoreCase(c.args[2], "after")) return void(c.syntaxError());
    List* list = nullptr;
    if (!c.fetch(c.args[1], list)) return;
    if (list == nullptr) return c.reply.integer(0);
    for (std::size_t i = 0; i < list->size(); ++i) {
        if ((*list)[i] != c.args[3]) continue;
        list->insertAt(before ? i : i + 1, std::string(c.args[4]));
        c.changed(c.args[1]);
        return c.reply.integer(list->size());
    }
    c.reply.integer(-1);
}

void ltrim(Command& c) {
    std::int64_t start = 0;
    std::int64_t stop = 0;
    List* list = nullptr;
    if (!c.parse(c.args[2], start) || !c.parse(c.args[3], stop) || !c.fetch(c.args[1], list)) return;
    if (list) {
        const IndexRange range = resolveRange(start, stop, list->size());
        if (range.count() != list->size()) c.changed(c.args[1]);
        list->keepRange(range.first, range.count());
        c.eraseIfEmpty(c.args[1], *list);
    }
    c.reply.ok();
}

// LREM key count value: count > 0 from the head, < 0 from the tail, 0 all.
void lrem(Command& c) {
    std::int64_t count = 0;
    List* list = nullptr;
    if (!c.parse(c.args[2], count) || !c.fetch(c.args[1], list)) return;
    if (list == nullptr) return c.reply.integer(0);
    const std::size_t limit = count == 0  ? SIZE_MAX
                              : count > 0 ? static_cast<std::size_t>(count)
                                          : std::size_t{0} - static_cast<std::size_t>(count);
    const auto matches = [&](const std::string& value) { return value == c.args[3]; };
    const std::size_t removed = list->removeIf(matches, limit, count < 0);
    if (removed > 0) c.changed(c.args[1]);
    c.eraseIfEmpty(c.args[1], *list);
    c.reply.integer(removed);
}

// LPOS key element [RANK rank] [COUNT num] [MAXLEN len]
void lpos(Command& c) {
    std::int64_t rank = 1;
    std::int64_t limit = 0;
    std::optional<std::int64_t> count;
    for (std::size_t i = 3; i < c.args.size(); i += 2) {
        if (i + 1 >= c.args.size()) return void(c.syntaxError());
        const auto value = parseInt(c.args[i + 1]);
        if (equalsIgnoreCase(c.args[i], "rank")) {
            if (!c.parse(c.args[i + 1], rank)) return;
            if (rank == INT64_MIN) return void(c.fail("ERR value is out of range"));
            if (rank == 0) {
                return void(
                    c.fail("ERR RANK can't be zero: use 1 to start from the first match, 2 from the second "
                           "... or use negative to start from the end of the list"));
            }
        } else if (equalsIgnoreCase(c.args[i], "count")) {
            if (!value || *value < 0) return void(c.fail("ERR COUNT can't be negative"));
            count = value;
        } else if (equalsIgnoreCase(c.args[i], "maxlen")) {
            if (!value || *value < 0) return void(c.fail("ERR MAXLEN can't be negative"));
            limit = *value;
        } else {
            return void(c.syntaxError());
        }
    }
    List* list = nullptr;
    if (!c.fetch(c.args[1], list)) return;

    std::vector<std::size_t> found;
    const std::size_t size = list ? list->size() : 0;
    const std::size_t looked = limit == 0 ? size : std::min(size, static_cast<std::size_t>(limit));
    std::int64_t toSkip = (rank > 0 ? rank : -rank) - 1;
    for (std::size_t i = 0; i < looked; ++i) {
        const std::size_t index = rank > 0 ? i : size - 1 - i;
        if ((*list)[index] != c.args[2] || toSkip-- > 0) continue;
        found.push_back(index);
        if (!count || static_cast<std::int64_t>(found.size()) == *count) break;
    }
    if (!count) return found.empty() ? c.reply.null() : c.reply.integer(found[0]);
    c.reply.array(found.size());
    for (const std::size_t index : found) c.reply.integer(index);
}

constexpr CommandSpec kSpecs[] = {
    {"lpush", -3, kStore, lpush, "key element [element ...]", "Adds to the start of a list"},
    {"rpush", -3, kStore, rpush, "key element [element ...]", "Adds to the end of a list"},
    {"lpushx", -3, kStore, lpushx, "key element [element ...]", "Adds to the start of a list if it exists"},
    {"rpushx", -3, kStore, rpushx, "key element [element ...]", "Adds to the end of a list if it exists"},
    {"lpop", -2, kWrite, lpop, "key [count]", "Takes elements from the start of a list"},
    {"rpop", -2, kWrite, rpop, "key [count]", "Takes elements from the end of a list"},
    {"blpop", -3, kWrite, blpop, "key [key ...] timeout", "Like LPOP, but waits until there is an element"},
    {"brpop", -3, kWrite, brpop, "key [key ...] timeout", "Like RPOP, but waits until there is an element"},
    {"lmove", 5, kStore, lmove, "source destination <LEFT|RIGHT> <LEFT|RIGHT>",
     "Moves an element to another list"},
    {"blmove", 6, kStore, blmove, "source destination <LEFT|RIGHT> <LEFT|RIGHT> timeout",
     "Like LMOVE, but waits until there is an element"},
    {"rpoplpush", 3, kStore, rpoplpush, "source destination",
     "Moves the last element to the start of another list"},
    {"brpoplpush", 4, kStore, brpoplpush, "source destination timeout",
     "Like RPOPLPUSH, but waits until there is an element"},
    {"llen", 2, kRead, llen, "key", "The length of a list"},
    {"lrange", 4, kRead, lrange, "key start stop", "A part of a list"},
    {"lindex", 3, kRead, lindex, "key index", "One element of a list"},
    {"lpos", -3, kRead, lpos, "key element [RANK rank] [COUNT num-matches] [MAXLEN len]",
     "Where an element is in a list"},
    {"lset", 4, kStore, lset, "key index element", "Replaces one element of a list"},
    {"linsert", 5, kStore, linsert, "key <BEFORE|AFTER> pivot element",
     "Inserts next to another element of a list"},
    {"ltrim", 4, kWrite, ltrim, "key start stop", "Keeps only a part of a list"},
    {"lrem", 4, kWrite, lrem, "key count element", "Removes equal elements from a list"},
};

}  // namespace

std::span<const CommandSpec> listCommands() { return kSpecs; }

}  // namespace mr
