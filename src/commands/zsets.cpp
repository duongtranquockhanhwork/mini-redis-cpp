#include <cmath>

#include "commands/commands.hpp"

namespace mr {
namespace {

struct AddOptions {
    bool nx = false;  // only add new members
    bool xx = false;  // only update existing members
    bool gt = false;  // only raise a score
    bool lt = false;  // only lower a score
    bool countChanged = false;
    bool increment = false;
};

void replyScore(Command& c, std::optional<double> score) {
    score ? reply::number(c.out, *score) : reply::null(c.out);
}

void zaddWith(Command& c, const AddOptions& options, std::size_t firstPair) {
    const Args pairs = c.args.subspan(firstPair);
    // Validate every score before touching anything: the command is atomic.
    std::vector<double> scores;
    for (std::size_t i = 0; i < pairs.size(); i += 2) {
        double score = 0;
        if (!c.parse(pairs[i], score)) return;
        scores.push_back(score);
    }
    ZSet* zset = c.fetchOrCreate<ZSet>(c.args[1]);
    if (zset == nullptr) return;

    std::int64_t added = 0;
    std::int64_t updated = 0;
    std::optional<double> result;
    for (std::size_t i = 0; i < scores.size(); ++i) {
        const auto member = pairs[2 * i + 1];
        const auto old = zset->score(member);
        double score = scores[i];
        if (old ? options.nx : options.xx) continue;
        if (options.increment && old) {
            score += *old;
            if (std::isnan(score)) {
                c.fail("ERR resulting score is not a number (NaN)");
                return;
            }
        }
        if (old && ((options.gt && score <= *old) || (options.lt && score >= *old))) continue;
        result = score;
        if (zset->set(member, score))
            ++added;
        else if (*old != score)
            ++updated;
    }
    c.eraseIfEmpty(c.args[1], *zset);  // XX on a missing key adds nothing
    c.changed = added + updated > 0;
    if (options.increment) return replyScore(c, result);
    reply::integer(c.out, options.countChanged ? added + updated : added);
}

void zadd(Command& c) {
    AddOptions options;
    std::size_t i = 2;
    for (; i < c.args.size(); ++i) {
        if (equalsIgnoreCase(c.args[i], "nx"))
            options.nx = true;
        else if (equalsIgnoreCase(c.args[i], "xx"))
            options.xx = true;
        else if (equalsIgnoreCase(c.args[i], "gt"))
            options.gt = true;
        else if (equalsIgnoreCase(c.args[i], "lt"))
            options.lt = true;
        else if (equalsIgnoreCase(c.args[i], "ch"))
            options.countChanged = true;
        else if (equalsIgnoreCase(c.args[i], "incr"))
            options.increment = true;
        else
            break;
    }
    const std::size_t rest = c.args.size() - i;
    if (rest == 0 || rest % 2 != 0) return void(c.syntaxError());
    if (options.nx && options.xx) {
        return void(c.fail("ERR XX and NX options at the same time are not compatible"));
    }
    if ((options.gt && options.lt) || (options.nx && (options.gt || options.lt))) {
        return void(c.fail("ERR GT, LT, and/or NX options at the same time are not compatible"));
    }
    if (options.increment && rest != 2) {
        return void(c.fail("ERR INCR option supports a single increment-element pair"));
    }
    zaddWith(c, options, i);
}

void zincrby(Command& c) {
    AddOptions options;
    options.increment = true;
    zaddWith(c, options, 2);
}

void zrem(Command& c) {
    ZSet* zset = nullptr;
    if (!c.fetch(c.args[1], zset)) return;
    std::int64_t removed = 0;
    if (zset) {
        for (const auto member : c.args.subspan(2)) removed += zset->erase(member);
        c.eraseIfEmpty(c.args[1], *zset);
    }
    c.changed = removed > 0;
    reply::integer(c.out, removed);
}

void zscore(Command& c) {
    ZSet* zset = nullptr;
    if (c.fetch(c.args[1], zset)) replyScore(c, zset ? zset->score(c.args[2]) : std::nullopt);
}

void zcard(Command& c) {
    ZSet* zset = nullptr;
    if (c.fetch(c.args[1], zset)) reply::integer(c.out, zset ? static_cast<std::int64_t>(zset->size()) : 0);
}

void rankWith(Command& c, bool reverse) {
    ZSet* zset = nullptr;
    if (!c.fetch(c.args[1], zset)) return;
    const auto rank = zset ? zset->rank(c.args[2]) : std::nullopt;
    if (!rank) return reply::null(c.out);
    reply::integer(c.out, static_cast<std::int64_t>(reverse ? zset->size() - 1 - *rank : *rank));
}

void zrank(Command& c) { rankWith(c, false); }
void zrevrank(Command& c) { rankWith(c, true); }

// "5", "(5" (exclusive), "-inf", "+inf"
bool parseBound(std::string_view text, double& value, bool& exclusive) {
    exclusive = text.starts_with('(');
    const auto parsed = parseDouble(exclusive ? text.substr(1) : text);
    if (parsed) value = *parsed;
    return parsed.has_value();
}

bool parseScoreRange(Command& c, std::string_view min, std::string_view max, ScoreRange& range) {
    return (parseBound(min, range.min, range.minExclusive) &&
            parseBound(max, range.max, range.maxExclusive)) ||
           c.fail("ERR min or max is not a float");
}

// Positions of the members whose score is inside the range.
IndexRange locate(const ZSet& zset, const ScoreRange& range) {
    const std::size_t first = zset.order().countBelow(range);
    return {first, std::max(first, zset.order().countUpTo(range))};
}

void zcount(Command& c) {
    ScoreRange range{};
    ZSet* zset = nullptr;
    if (!parseScoreRange(c, c.args[2], c.args[3], range) || !c.fetch(c.args[1], zset)) return;
    reply::integer(c.out, zset ? static_cast<std::int64_t>(locate(*zset, range).count()) : 0);
}

struct RangeQuery {
    bool byScore = false;
    bool reverse = false;
    bool withScores = false;
    std::optional<std::int64_t> offset = std::nullopt;
    std::int64_t limit = -1;
};

// Every range command ends up here. Both kinds of query are first turned into
// a range of positions, so reversal and LIMIT need no special cases.
void runRange(Command& c, const RangeQuery& query, std::string_view start, std::string_view stop) {
    ScoreRange scores{};
    std::int64_t from = 0;
    std::int64_t to = 0;
    if (query.byScore) {
        // A reversed score query names the maximum first.
        if (query.reverse) std::swap(start, stop);
        if (!parseScoreRange(c, start, stop, scores)) return;
    } else if (!c.parse(start, from) || !c.parse(stop, to)) {
        return;
    }
    ZSet* zset = nullptr;
    if (!c.fetch(c.args[1], zset)) return;
    if (zset == nullptr) return reply::array(c.out, 0);

    const std::size_t size = zset->size();
    IndexRange range = query.byScore ? locate(*zset, scores) : resolveRange(from, to, size);
    // From here on positions count from the end when reversed.
    if (query.byScore && query.reverse) range = {size - range.last, size - range.first};
    if (query.offset) {
        const std::size_t skip = *query.offset < 0
                                     ? range.count()
                                     : std::min(static_cast<std::size_t>(*query.offset), range.count());
        range.first += skip;
        if (query.limit >= 0) {
            range.last = range.first + std::min(static_cast<std::size_t>(query.limit), range.count());
        }
    }

    reply::array(c.out, range.count() * (query.withScores ? 2 : 1));
    if (range.count() == 0) return;
    SkipList::Node* node = zset->order().at(query.reverse ? size - 1 - range.first : range.first);
    for (std::size_t left = range.count(); left > 0; --left) {
        reply::bulk(c.out, node->member);
        if (query.withScores) reply::number(c.out, node->score);
        node = query.reverse ? node->prev : node->next();
    }
}

// Parses trailing options. ZRANGE accepts all of them; its older siblings
// have the direction and the kind of range in their name.
bool parseRangeOptions(Command& c, RangeQuery& query, bool isZrange) {
    for (std::size_t i = 4; i < c.args.size(); ++i) {
        const auto option = c.args[i];
        if (equalsIgnoreCase(option, "withscores")) {
            query.withScores = true;
        } else if (equalsIgnoreCase(option, "limit") && i + 2 < c.args.size()) {
            std::int64_t offset = 0;
            if (!c.parse(c.args[i + 1], offset) || !c.parse(c.args[i + 2], query.limit)) return false;
            query.offset = offset;
            i += 2;
        } else if (isZrange && equalsIgnoreCase(option, "byscore")) {
            query.byScore = true;
        } else if (isZrange && equalsIgnoreCase(option, "rev")) {
            query.reverse = true;
        } else {
            return c.syntaxError();
        }
    }
    if (query.offset && !query.byScore) {
        return c.fail(
            "ERR syntax error, LIMIT is only supported in combination with either BYSCORE or BYLEX");
    }
    return true;
}

void rangeCommand(Command& c, RangeQuery query, bool isZrange) {
    if (parseRangeOptions(c, query, isZrange)) runRange(c, query, c.args[2], c.args[3]);
}

void zrange(Command& c) { rangeCommand(c, {}, true); }
void zrevrange(Command& c) { rangeCommand(c, {.reverse = true}, false); }
void zrangebyscore(Command& c) { rangeCommand(c, {.byScore = true}, false); }
void zrevrangebyscore(Command& c) { rangeCommand(c, {.byScore = true, .reverse = true}, false); }

// Removes the members at the given positions, collecting them if asked.
void removeRange(ZSet& zset, IndexRange range,
                 std::vector<std::pair<std::string, double>>* removed = nullptr) {
    SkipList::Node* node = zset.order().at(range.first);
    for (std::size_t left = range.count(); left > 0; --left) {
        SkipList::Node* next = node->next();
        std::string member(node->member);
        const double score = node->score;
        zset.erase(member);
        if (removed) removed->emplace_back(std::move(member), score);
        node = next;
    }
}

void finishRemoval(Command& c, ZSet* zset, IndexRange range) {
    if (zset) {
        removeRange(*zset, range);
        c.eraseIfEmpty(c.args[1], *zset);
    }
    c.changed = range.count() > 0;
    reply::integer(c.out, static_cast<std::int64_t>(range.count()));
}

void zremrangebyscore(Command& c) {
    ScoreRange scores{};
    ZSet* zset = nullptr;
    if (!parseScoreRange(c, c.args[2], c.args[3], scores) || !c.fetch(c.args[1], zset)) return;
    finishRemoval(c, zset, zset ? locate(*zset, scores) : IndexRange{});
}

void zremrangebyrank(Command& c) {
    std::int64_t start = 0;
    std::int64_t stop = 0;
    ZSet* zset = nullptr;
    if (!c.parse(c.args[2], start) || !c.parse(c.args[3], stop) || !c.fetch(c.args[1], zset)) return;
    finishRemoval(c, zset, resolveRange(start, stop, zset ? zset->size() : 0));
}

void popWith(Command& c, bool max) {
    if (c.args.size() > 3) return void(c.syntaxError());
    std::int64_t count = 1;
    if (c.args.size() == 3) {
        const auto parsed = parseInt(c.args[2]);
        if (!parsed || *parsed < 0) return void(c.fail("ERR value is out of range, must be positive"));
        count = *parsed;
    }
    ZSet* zset = nullptr;
    if (!c.fetch(c.args[1], zset)) return;
    std::vector<std::pair<std::string, double>> popped;
    if (zset) {
        const std::size_t take = std::min(static_cast<std::size_t>(count), zset->size());
        const std::size_t first = max ? zset->size() - take : 0;
        removeRange(*zset, {first, first + take}, &popped);
        c.eraseIfEmpty(c.args[1], *zset);
    }
    if (max) std::reverse(popped.begin(), popped.end());
    c.changed = !popped.empty();
    reply::array(c.out, popped.size() * 2);
    for (const auto& [member, score] : popped) {
        reply::bulk(c.out, member);
        reply::number(c.out, score);
    }
}

void zpopmin(Command& c) { popWith(c, false); }
void zpopmax(Command& c) { popWith(c, true); }

constexpr unsigned kStore = kWrite | kGrows;
constexpr CommandSpec kSpecs[] = {
    {"zadd", -4, kStore, zadd},
    {"zincrby", 4, kStore, zincrby},
    {"zrem", -3, kWrite, zrem},
    {"zscore", 3, kRead, zscore},
    {"zcard", 2, kRead, zcard},
    {"zrank", 3, kRead, zrank},
    {"zrevrank", 3, kRead, zrevrank},
    {"zcount", 4, kRead, zcount},
    {"zrange", -4, kRead, zrange},
    {"zrevrange", -4, kRead, zrevrange},
    {"zrangebyscore", -4, kRead, zrangebyscore},
    {"zrevrangebyscore", -4, kRead, zrevrangebyscore},
    {"zremrangebyscore", 4, kWrite, zremrangebyscore},
    {"zremrangebyrank", 4, kWrite, zremrangebyrank},
    {"zpopmin", -2, kWrite, zpopmin},
    {"zpopmax", -2, kWrite, zpopmax},
};

}  // namespace

std::span<const CommandSpec> zsetCommands() { return kSpecs; }

}  // namespace mr
