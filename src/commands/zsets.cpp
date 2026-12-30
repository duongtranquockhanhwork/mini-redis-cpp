#include <cmath>
#include <map>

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

void replyScore(Command& c, std::optional<double> score) { score ? c.reply.number(*score) : c.reply.null(); }

// A list of members, each with its score if asked. RESP3 clients get one pair
// per member, the others get a flat list.
void beginMembers(Command& c, std::size_t count, bool withScores) {
    c.reply.array(count * (withScores && !c.reply.resp3() ? 2 : 1));
}
void replyMember(Command& c, std::string_view member, double score, bool withScores) {
    if (withScores && c.reply.resp3()) c.reply.array(2);
    c.reply.bulk(member);
    if (withScores) c.reply.number(score);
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
            if (std::isnan(score)) return void(c.fail("ERR resulting score is not a number (NaN)"));
        }
        if (old && ((options.gt && score <= *old) || (options.lt && score >= *old))) continue;
        result = score;
        if (zset->set(member, score))
            ++added;
        else if (*old != score)
            ++updated;
    }
    c.eraseIfEmpty(c.args[1], *zset);  // XX on a missing key adds nothing
    if (added + updated > 0) c.changed(c.args[1]);
    if (options.increment) return replyScore(c, result);
    c.reply.integer(options.countChanged ? added + updated : added);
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
    if (removed > 0) c.changed(c.args[1]);
    c.reply.integer(removed);
}

void zscore(Command& c) {
    ZSet* zset = nullptr;
    if (c.fetch(c.args[1], zset)) replyScore(c, zset ? zset->score(c.args[2]) : std::nullopt);
}

void zmscore(Command& c) {
    ZSet* zset = nullptr;
    if (!c.fetch(c.args[1], zset)) return;
    c.reply.array(c.args.size() - 2);
    for (const auto member : c.args.subspan(2)) replyScore(c, zset ? zset->score(member) : std::nullopt);
}

void zcard(Command& c) {
    ZSet* zset = nullptr;
    if (c.fetch(c.args[1], zset)) c.reply.integer(zset ? zset->size() : 0);
}

void rankWith(Command& c, bool reverse) {
    ZSet* zset = nullptr;
    if (!c.fetch(c.args[1], zset)) return;
    const auto rank = zset ? zset->rank(c.args[2]) : std::nullopt;
    if (!rank) return c.reply.null();
    c.reply.integer(reverse ? zset->size() - 1 - *rank : *rank);
}

void zrank(Command& c) { rankWith(c, false); }
void zrevrank(Command& c) { rankWith(c, true); }

// The three ways to name a range. All of them are turned into positions, so
// that everything after that needs no special cases.
enum class RangeBy { Rank, Score, Lex };

// One end of a score range ("5", "(5", "-inf") or of a range by name
// ("[a", "(a", "-", "+"). A parenthesis excludes the value itself.
struct Bound {
    double score = 0;
    std::string_view member;
    int infinity = 0;  // -1 for "-" and 1 for "+"
    bool exclusive = false;

    bool parse(std::string_view text, RangeBy by) {
        exclusive = text.starts_with('(');
        if (by == RangeBy::Score) {
            const auto parsed = parseDouble(exclusive ? text.substr(1) : text);
            score = parsed.value_or(0);
            return parsed.has_value();
        }
        if (text == "-" || text == "+") {
            infinity = text == "+" ? 1 : -1;
            return true;
        }
        member = text.substr(std::min<std::size_t>(text.size(), 1));
        return exclusive || text.starts_with('[');
    }

    // Negative if the element comes before the bound, 0 if it is right on it.
    int compare(std::string_view otherMember, double otherScore, RangeBy by) const {
        if (by == RangeBy::Score) return otherScore < score ? -1 : otherScore > score;
        return infinity != 0 ? -infinity : otherMember.compare(member);
    }
};

IndexRange locate(const ZSet& zset, const Bound& min, const Bound& max, RangeBy by) {
    const std::size_t first = zset.countWhile([&](std::string_view member, double score) {
        const int order = min.compare(member, score, by);
        return order < 0 || (order == 0 && min.exclusive);
    });
    const std::size_t last = zset.countWhile([&](std::string_view member, double score) {
        const int order = max.compare(member, score, by);
        return order < 0 || (order == 0 && !max.exclusive);
    });
    return {first, std::max(first, last)};
}

struct RangeQuery {
    RangeBy by = RangeBy::Rank;
    bool reverse = false;
    bool withScores = false;
    std::int64_t offset = 0;
    std::int64_t limit = -1;
};

// Finds the sorted set at key and the positions that a query selects. For a
// reversed query they count from the end. Returns false after an error.
bool select(Command& c, std::string_view key, std::string_view start, std::string_view stop,
            const RangeQuery& query, ZSet*& zset, IndexRange& range) {
    range = {};
    if (query.by == RangeBy::Rank) {
        std::int64_t from = 0;
        std::int64_t to = 0;
        if (!c.parse(start, from) || !c.parse(stop, to) || !c.fetch(key, zset)) return false;
        range = resolveRange(from, to, zset ? zset->size() : 0);
        return true;
    }
    // A reversed query names the maximum first.
    if (query.reverse) std::swap(start, stop);
    Bound min;
    Bound max;
    if (!min.parse(start, query.by) || !max.parse(stop, query.by)) {
        return c.fail(query.by == RangeBy::Score ? "ERR min or max is not a float"
                                                 : "ERR min or max not valid string range item");
    }
    if (!c.fetch(key, zset)) return false;
    if (zset == nullptr) return true;
    range = locate(*zset, min, max, query.by);
    if (query.reverse) range = {zset->size() - range.last, zset->size() - range.first};
    range.first +=
        query.offset < 0 ? range.count() : std::min(static_cast<std::size_t>(query.offset), range.count());
    if (query.limit >= 0) {
        range.last = range.first + std::min(static_cast<std::size_t>(query.limit), range.count());
    }
    return true;
}

// Calls f(member, score) for the selected positions, in the order of the query.
template <class F>
void visit(const ZSet& zset, const RangeQuery& query, IndexRange range, F f) {
    const std::size_t first = query.reverse ? zset.size() - 1 - range.first : range.first;
    zset.visit(first, range.count(), query.reverse, f);
}

// Options after the range. ZRANGE and ZRANGESTORE accept nearly all of them;
// the older commands have the direction and the kind of range in their name.
bool parseRangeOptions(Command& c, std::size_t at, RangeQuery& query, bool isZrange, bool store) {
    for (std::size_t i = at; i < c.args.size(); ++i) {
        const auto option = c.args[i];
        if (!store && equalsIgnoreCase(option, "withscores")) {
            query.withScores = true;
        } else if (equalsIgnoreCase(option, "limit") && i + 2 < c.args.size()) {
            if (!c.parse(c.args[i + 1], query.offset) || !c.parse(c.args[i + 2], query.limit)) return false;
            i += 2;
        } else if (isZrange && equalsIgnoreCase(option, "byscore")) {
            query.by = RangeBy::Score;
        } else if (isZrange && equalsIgnoreCase(option, "bylex")) {
            query.by = RangeBy::Lex;
        } else if (isZrange && equalsIgnoreCase(option, "rev")) {
            query.reverse = true;
        } else {
            return c.syntaxError();
        }
    }
    if (query.limit != -1 && query.by == RangeBy::Rank) {
        return c.fail(
            "ERR syntax error, LIMIT is only supported in combination with either BYSCORE or BYLEX");
    }
    if (query.withScores && query.by == RangeBy::Lex) {
        return c.fail("ERR syntax error, WITHSCORES not supported in combination with BYLEX");
    }
    return true;
}

void rangeCommand(Command& c, RangeQuery query, bool isZrange = false) {
    ZSet* zset = nullptr;
    IndexRange range;
    if (!parseRangeOptions(c, 4, query, isZrange, false) ||
        !select(c, c.args[1], c.args[2], c.args[3], query, zset, range)) {
        return;
    }
    beginMembers(c, range.count(), query.withScores);
    if (range.count() == 0) return;
    visit(*zset, query, range,
          [&](std::string_view member, double score) { replyMember(c, member, score, query.withScores); });
}

void zrange(Command& c) { rangeCommand(c, {}, true); }
void zrevrange(Command& c) { rangeCommand(c, {.reverse = true}); }
void zrangebyscore(Command& c) { rangeCommand(c, {.by = RangeBy::Score}); }
void zrevrangebyscore(Command& c) { rangeCommand(c, {.by = RangeBy::Score, .reverse = true}); }
void zrangebylex(Command& c) { rangeCommand(c, {.by = RangeBy::Lex}); }
void zrevrangebylex(Command& c) { rangeCommand(c, {.by = RangeBy::Lex, .reverse = true}); }

void zrangestore(Command& c) {
    RangeQuery query;
    ZSet* zset = nullptr;
    IndexRange range;
    if (!parseRangeOptions(c, 5, query, true, true) ||
        !select(c, c.args[2], c.args[3], c.args[4], query, zset, range)) {
        return;
    }
    ZSet result;
    if (range.count() > 0) {
        visit(*zset, query, range, [&](std::string_view member, double score) { result.set(member, score); });
    }
    c.reply.integer(result.size());
    c.storeResult(c.args[1], std::move(result));
}

void countWith(Command& c, RangeBy by) {
    ZSet* zset = nullptr;
    IndexRange range;
    if (select(c, c.args[1], c.args[2], c.args[3], {.by = by}, zset, range)) c.reply.integer(range.count());
}

void zcount(Command& c) { countWith(c, RangeBy::Score); }
void zlexcount(Command& c) { countWith(c, RangeBy::Lex); }

void removeRange(Command& c, RangeBy by) {
    ZSet* zset = nullptr;
    IndexRange range;
    if (!select(c, c.args[1], c.args[2], c.args[3], {.by = by}, zset, range)) return;
    if (range.count() > 0) {
        zset->eraseRange(range.first, range.count());
        c.changed(c.args[1]);
        c.eraseIfEmpty(c.args[1], *zset);
    }
    c.reply.integer(range.count());
}

void zremrangebyrank(Command& c) { removeRange(c, RangeBy::Rank); }
void zremrangebyscore(Command& c) { removeRange(c, RangeBy::Score); }
void zremrangebylex(Command& c) { removeRange(c, RangeBy::Lex); }

// Takes members from one end, after passing them to f(member, score).
template <class F>
void take(Command& c, std::string_view key, ZSet& zset, bool max, std::size_t count, F f) {
    zset.visit(max ? zset.size() - 1 : 0, count, max, f);
    zset.eraseRange(max ? zset.size() - count : 0, count);
    if (count > 0) c.changed(key);
    c.eraseIfEmpty(key, zset);
}

void pop(Command& c, bool max) {
    if (c.args.size() > 3) return void(c.syntaxError());
    const bool withCount = c.args.size() == 3;
    std::int64_t count = 1;
    if (withCount && !c.parsePositive(c.args[2], count)) return;
    ZSet* zset = nullptr;
    if (!c.fetch(c.args[1], zset)) return;
    if (zset == nullptr) return c.reply.array(0);
    const std::size_t taken = std::min(static_cast<std::size_t>(count), zset->size());
    if (withCount) {
        beginMembers(c, taken, true);
    } else {
        c.reply.array(2);
    }
    take(c, c.args[1], *zset, max, taken, [&](std::string_view member, double score) {
        if (withCount) return replyMember(c, member, score, true);
        c.reply.bulk(member);
        c.reply.number(score);
    });
}

void zpopmin(Command& c) { pop(c, false); }
void zpopmax(Command& c) { pop(c, true); }

void blockingPop(Command& c, bool max) {
    const Args keys = c.args.subspan(1, c.args.size() - 2);
    std::int64_t timeout = 0;
    if (!parseTimeout(c, c.args.back(), timeout)) return;
    for (const auto key : keys) {
        ZSet* zset = nullptr;
        if (!c.fetchOrWait(key, zset)) return;
        if (zset == nullptr) continue;
        c.logAs = {max ? "ZPOPMAX" : "ZPOPMIN", std::string(key)};
        c.reply.array(3);
        c.reply.bulk(key);
        return take(c, key, *zset, max, 1, [&](std::string_view member, double score) {
            c.reply.bulk(member);
            c.reply.number(score);
        });
    }
    c.waitFor(keys, timeout);
}

void bzpopmin(Command& c) { blockingPop(c, false); }
void bzpopmax(Command& c) { blockingPop(c, true); }

void zrandmember(Command& c) {
    const bool withScores = c.args.size() == 4 && equalsIgnoreCase(c.args[3], "withscores");
    std::int64_t count = 1;
    if (c.args.size() > 2 && !parseRandomCount(c, c.args[2], count)) return;
    if (c.args.size() > 4 || (c.args.size() == 4 && !withScores)) return void(c.syntaxError());
    ZSet* zset = nullptr;
    if (!c.fetch(c.args[1], zset)) return;
    if (c.args.size() == 2) return zset ? c.reply.bulk(zset->random(c.db.random()).first) : c.reply.null();
    if (zset == nullptr) return c.reply.array(0);
    const auto picked = pickRandom(c.db.random(), *zset, count);
    beginMembers(c, picked.size(), withScores);
    for (const auto& [member, score] : picked) replyMember(c, member, score, withScores);
}

// Union, intersection and difference also take plain sets, as if every member
// had the score 1.
struct Source {
    ZSet* zset = nullptr;
    Set* set = nullptr;
    double weight = 1;

    std::size_t size() const { return zset ? zset->size() : set ? set->size() : 0; }
    std::optional<double> score(std::string_view member) const {
        if (zset) return zset->score(member);
        return set && set->contains(member) ? std::optional(1.0) : std::nullopt;
    }
    template <class F>
    void forEach(F&& f) const {
        if (zset) zset->forEach(f);
        if (set) set->forEach([&](std::string_view member) { f(member, 1.0); });
    }
    double weighted(double value) const {
        const double product = weight * value + 0.0;  // turns -0 into 0
        return std::isnan(product) ? 0 : product;     // zero times infinity
    }
};

enum class Combine { Union, Intersection, Difference };

struct CombineRequest {
    std::vector<Source> sources;
    double (*aggregate)(double, double) = nullptr;
    bool withScores = false;
    std::int64_t limit = 0;

    static double sum(double a, double b) { return std::isnan(a + b) ? 0 : a + b; }  // inf - inf
    static double min(double a, double b) { return std::min(a, b); }
    static double max(double a, double b) { return std::max(a, b); }

    // "numkeys key [key ...]" and the options after it.
    bool parse(Command& c, std::size_t at, Combine how, bool store, bool countOnly) {
        std::int64_t count = 0;
        if (!c.parse(c.args[at], count)) return false;
        if (count < 1) {
            return c.fail("ERR at least 1 input key is needed for '" + toLower(c.args[0]) + "' command");
        }
        if (count > static_cast<std::int64_t>(c.args.size() - at - 1)) return c.syntaxError();
        const Args keys = c.args.subspan(at + 1, static_cast<std::size_t>(count));
        for (const auto key : keys) {
            Source source;
            if (Keyspace::Entry* entry = c.db.find(key)) {
                source.zset = entry->value.get<ZSet>();
                source.set = entry->value.get<Set>();
                if (!source.zset && !source.set) return c.wrongType();
            }
            sources.push_back(source);
        }

        aggregate = sum;
        const bool weighable = how != Combine::Difference && !countOnly;
        for (std::size_t i = at + 1 + keys.size(); i < c.args.size(); ++i) {
            const std::string option = toLower(c.args[i].substr(0, 16));
            const std::size_t left = c.args.size() - i - 1;
            if (weighable && option == "weights" && left >= sources.size()) {
                for (Source& source : sources) {
                    const auto weight = parseDouble(c.args[++i]);
                    if (!weight) return c.fail("ERR weight value is not a float");
                    source.weight = *weight;
                }
            } else if (weighable && option == "aggregate" && left >= 1) {
                const std::string name = toLower(c.args[++i].substr(0, 16));
                if (name != "sum" && name != "min" && name != "max") return c.syntaxError();
                aggregate = name == "sum" ? sum : name == "min" ? min : max;
            } else if (option == "withscores" && !store && !countOnly) {
                withScores = true;
            } else if (option == "limit" && countOnly && left >= 1) {
                const auto value = parseInt(c.args[++i]);
                if (!value || *value < 0) return c.fail("ERR LIMIT can't be negative");
                limit = *value;
            } else {
                return c.syntaxError();
            }
        }
        // Walking the smallest one and looking into the others is cheapest.
        if (how != Combine::Difference) {
            std::stable_sort(sources.begin(), sources.end(),
                             [](const Source& a, const Source& b) { return a.size() < b.size(); });
        }
        return true;
    }

    // Calls f(member, score) for every member that all sources have, until it
    // returns false.
    template <class F>
    void forEachCommon(F f) const {
        bool more = true;
        sources[0].forEach([&](std::string_view member, double first) {
            if (!more) return;
            double score = sources[0].weighted(first);
            for (std::size_t i = 1; i < sources.size(); ++i) {
                const auto other = sources[i].score(member);
                if (!other) return;
                score = aggregate(score, sources[i].weight * *other);  // copes with NaN itself
            }
            more = f(member, score);
        });
    }

    ZSet run(Combine how) const {
        ZSet result;
        if (how == Combine::Intersection) {
            forEachCommon([&](std::string_view member, double score) {
                result.set(member, score);
                return true;
            });
        } else if (how == Combine::Union) {
            Dict<double> scores;  // sorted only once they are final
            for (const Source& source : sources) {
                source.forEach([&](std::string_view member, double score) {
                    auto [entry, isNew] = scores.findOrInsert(member);
                    score = source.weighted(score);
                    entry->value = isNew ? score : aggregate(entry->value, score);
                });
            }
            scores.forEach([&](const auto& entry) { result.set(entry.key, entry.value); });
        } else {
            sources[0].forEach([&](std::string_view member, double score) {
                const auto has = [&](const Source& other) { return other.score(member).has_value(); };
                if (std::none_of(sources.begin() + 1, sources.end(), has)) result.set(member, score);
            });
        }
        return result;
    }
};

void combine(Command& c, Combine how) {
    CombineRequest request;
    if (!request.parse(c, 1, how, false, false)) return;
    const ZSet result = request.run(how);
    beginMembers(c, result.size(), request.withScores);
    result.forEach(
        [&](std::string_view member, double score) { replyMember(c, member, score, request.withScores); });
}

void combineAndStore(Command& c, Combine how) {
    CombineRequest request;
    if (!request.parse(c, 2, how, true, false)) return;
    ZSet result = request.run(how);
    c.reply.integer(result.size());
    c.storeResult(c.args[1], std::move(result));
}

void zunion(Command& c) { combine(c, Combine::Union); }
void zinter(Command& c) { combine(c, Combine::Intersection); }
void zdiff(Command& c) { combine(c, Combine::Difference); }
void zunionstore(Command& c) { combineAndStore(c, Combine::Union); }
void zinterstore(Command& c) { combineAndStore(c, Combine::Intersection); }
void zdiffstore(Command& c) { combineAndStore(c, Combine::Difference); }

void zintercard(Command& c) {
    CombineRequest request;
    if (!request.parse(c, 1, Combine::Intersection, false, true)) return;
    std::int64_t count = 0;
    request.forEachCommon([&](std::string_view, double) { return ++count != request.limit; });
    c.reply.integer(count);
}

void zscan(Command& c) {
    ScanRequest request;
    ZSet* zset = nullptr;
    if (!request.parse(c, 2, false) || !c.fetch(c.args[1], zset)) return;
    std::vector<std::string> found;
    std::size_t visited = 0;
    request.run(visited, [&](std::uint64_t cursor) -> std::uint64_t {
        if (zset == nullptr) return 0;
        return zset->scan(cursor, [&](std::string_view member, double score) {
            ++visited;
            if (!globMatch(request.pattern, member)) return;
            found.emplace_back(member);
            found.push_back(formatDouble(score));
        });
    });
    request.reply(c, std::vector<std::string_view>(found.begin(), found.end()));
}

constexpr CommandSpec kSpecs[] = {
    {"zadd", -4, kStore, zadd, "key [NX|XX] [GT|LT] [CH] [INCR] score member [score member ...]",
     "Adds members to a sorted set or changes their scores"},
    {"zincrby", 4, kStore, zincrby, "key increment member", "Adds to a member's score"},
    {"zrem", -3, kWrite, zrem, "key member [member ...]", "Removes members from a sorted set"},
    {"zscore", 3, kRead, zscore, "key member", "A member's score"},
    {"zmscore", -3, kRead, zmscore, "key member [member ...]", "The scores of several members"},
    {"zcard", 2, kRead, zcard, "key", "The number of members of a sorted set"},
    {"zrank", 3, kRead, zrank, "key member", "A member's position, lowest score first"},
    {"zrevrank", 3, kRead, zrevrank, "key member", "A member's position, highest score first"},
    {"zcount", 4, kRead, zcount, "key min max", "Counts the members in a range of scores"},
    {"zlexcount", 4, kRead, zlexcount, "key min max", "Counts the members in a range of names"},
    {"zrange", -4, kRead, zrange, "key start stop [BYSCORE|BYLEX] [REV] [LIMIT offset count] [WITHSCORES]",
     "Members by position, score or name"},
    {"zrangestore", -5, kStore, zrangestore, "dst src min max [BYSCORE|BYLEX] [REV] [LIMIT offset count]",
     "Stores the result of ZRANGE"},
    {"zrevrange", -4, kRead, zrevrange, "key start stop [WITHSCORES]",
     "Members by position, highest score first"},
    {"zrangebyscore", -4, kRead, zrangebyscore, "key min max [WITHSCORES] [LIMIT offset count]",
     "Members in a range of scores"},
    {"zrevrangebyscore", -4, kRead, zrevrangebyscore, "key max min [WITHSCORES] [LIMIT offset count]",
     "Members in a range of scores, highest first"},
    {"zrangebylex", -4, kRead, zrangebylex, "key min max [LIMIT offset count]",
     "Members in a range of names"},
    {"zrevrangebylex", -4, kRead, zrevrangebylex, "key max min [LIMIT offset count]",
     "Members in a range of names, last first"},
    {"zremrangebyrank", 4, kWrite, zremrangebyrank, "key start stop", "Removes members by position"},
    {"zremrangebyscore", 4, kWrite, zremrangebyscore, "key min max",
     "Removes the members in a range of scores"},
    {"zremrangebylex", 4, kWrite, zremrangebylex, "key min max", "Removes the members in a range of names"},
    {"zpopmin", -2, kWrite, zpopmin, "key [count]", "Takes the members with the lowest scores"},
    {"zpopmax", -2, kWrite, zpopmax, "key [count]", "Takes the members with the highest scores"},
    {"bzpopmin", -3, kWrite, bzpopmin, "key [key ...] timeout",
     "Like ZPOPMIN, but waits until there is a member"},
    {"bzpopmax", -3, kWrite, bzpopmax, "key [key ...] timeout",
     "Like ZPOPMAX, but waits until there is a member"},
    {"zrandmember", -2, kRead, zrandmember, "key [count [WITHSCORES]]", "Random members of a sorted set"},
    {"zunion", -3, kRead, zunion,
     "numkeys key [key ...] [WEIGHTS weight [weight ...]] [AGGREGATE <SUM|MIN|MAX>] [WITHSCORES]",
     "Members that any of the sorted sets has"},
    {"zunionstore", -4, kStore, zunionstore,
     "destination numkeys key [key ...] [WEIGHTS weight [weight ...]] [AGGREGATE <SUM|MIN|MAX>]",
     "Stores the result of ZUNION"},
    {"zinter", -3, kRead, zinter,
     "numkeys key [key ...] [WEIGHTS weight [weight ...]] [AGGREGATE <SUM|MIN|MAX>] [WITHSCORES]",
     "Members that all the sorted sets have"},
    {"zinterstore", -4, kStore, zinterstore,
     "destination numkeys key [key ...] [WEIGHTS weight [weight ...]] [AGGREGATE <SUM|MIN|MAX>]",
     "Stores the result of ZINTER"},
    {"zintercard", -3, kRead, zintercard, "numkeys key [key ...] [LIMIT limit]",
     "Counts the result of ZINTER"},
    {"zdiff", -3, kRead, zdiff, "numkeys key [key ...] [WITHSCORES]",
     "Members of the first sorted set that are in no other"},
    {"zdiffstore", -4, kStore, zdiffstore, "destination numkeys key [key ...]", "Stores the result of ZDIFF"},
    {"zscan", -3, kRead, zscan, "key cursor [MATCH pattern] [COUNT count]",
     "Walks through a sorted set in small steps"},
};

}  // namespace

std::span<const CommandSpec> zsetCommands() { return kSpecs; }

}  // namespace mr
