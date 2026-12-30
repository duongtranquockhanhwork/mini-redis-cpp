#include "commands/commands.hpp"

namespace mr {
namespace {

// One argument of a command, as COMMAND DOCS describes it.
struct Argument {
    std::string name;
    std::string_view type;   // "key", "integer", "pure-token", "oneof", "block", ...
    std::string_view token;  // the word that comes first, e.g. LIMIT
    bool optional = false;
    bool multiple = false;
    std::vector<Argument> parts;  // of a oneof or a block
};

// Parses the notation that is used in every CommandSpec:
//   key [NX|XX] score member [score member ...]
// Words in capitals are typed as they are, [] is optional, <> only groups, |
// separates alternatives, and "..." means that what comes before may repeat.
class SyntaxParser {
public:
    explicit SyntaxParser(std::string_view text) : text_(text) {}

    std::vector<Argument> sequence() {
        std::vector<Argument> all;
        while (!text_.empty() && std::string_view("]>|").find(text_[0]) == std::string_view::npos) {
            const char first = text_[0];
            if (first == ' ') {
                text_.remove_prefix(1);
            } else if (first == '[' || first == '<') {
                text_.remove_prefix(1);
                Argument group = alternatives();
                text_.remove_prefix(1);
                if (repeats_) {
                    repeats_ = false;
                    markRepeated(all, group);
                } else {
                    group.optional = first == '[';
                    all.push_back(std::move(group));
                }
            } else {
                const std::string_view word = text_.substr(0, text_.find_first_of(" ]>|"));
                text_.remove_prefix(word.size());
                if (word == "...") {
                    repeats_ = true;
                } else {
                    all.push_back(describe(word));
                }
            }
        }
        return all;
    }

private:
    static Argument describe(std::string_view word) {
        constexpr std::string_view kKeys[] = {"key", "newkey", "source", "destination", "dst", "src"};
        constexpr std::string_view kIntegers[] = {"seconds", "milliseconds", "count",       "numkeys",
                                                  "cursor",  "index",        "offset",      "limit",
                                                  "rank",    "len",          "num-matches", "port"};
        const auto in = [&](auto& list) {
            return std::find(std::begin(list), std::end(list), word) != std::end(list);
        };
        Argument argument;
        argument.name = toLower(word);
        if (word[0] >= 'A' && word[0] <= 'Z') {
            argument.type = "pure-token";
            argument.token = word;
        } else {
            argument.type = in(kKeys)                  ? "key"
                            : in(kIntegers)            ? "integer"
                            : word == "pattern"        ? "pattern"
                            : word.starts_with("unix") ? "unix-time"
                                                       : "string";
        }
        return argument;
    }

    static Argument asOne(std::vector<Argument> parts) {
        if (parts.size() == 1) return std::move(parts[0]);
        const bool hasToken = !parts.empty() && parts[0].type == "pure-token";
        const std::string_view token = hasToken ? parts[0].token : "";
        if (hasToken && parts.size() == 2 && parts[1].token.empty() && !parts[1].optional) {
            parts[1].token = token;
            return std::move(parts[1]);
        }
        Argument block;
        block.type = "block";
        block.token = token;
        block.name = parts.empty() ? "" : parts[0].name;
        if (hasToken) parts.erase(parts.begin());
        block.parts = std::move(parts);
        return block;
    }

    Argument alternatives() {
        std::vector<Argument> all{asOne(sequence())};
        while (!text_.empty() && text_[0] == '|') {
            text_.remove_prefix(1);
            all.push_back(asOne(sequence()));
        }
        if (all.size() == 1) return std::move(all[0]);
        Argument choice;
        choice.name = all[0].name;
        choice.type = "oneof";
        choice.parts = std::move(all);
        return choice;
    }

    // "score member [score member ...]": the bracket says that the arguments
    // right before it may be repeated.
    static void markRepeated(std::vector<Argument>& all, const Argument& group) {
        const std::size_t count = group.type == "block" ? group.parts.size() : 1;
        if (count > 1) {
            const auto from = all.end() - static_cast<std::ptrdiff_t>(count);
            Argument block = asOne({from, all.end()});
            all.erase(from, all.end());
            all.push_back(std::move(block));
        }
        all.back().multiple = true;
    }

    std::string_view text_;
    bool repeats_ = false;
};

void replyArguments(ReplyWriter& reply, const std::vector<Argument>& arguments) {
    reply.array(arguments.size());
    for (const Argument& argument : arguments) {
        const std::size_t flags = std::size_t{argument.optional} + std::size_t{argument.multiple};
        reply.map(2 + std::size_t{!argument.token.empty()} + std::size_t{flags > 0} +
                  std::size_t{!argument.parts.empty()});
        reply.bulk("name");
        reply.bulk(argument.name);
        reply.bulk("type");
        reply.bulk(argument.type);
        if (!argument.token.empty()) {
            reply.bulk("token");
            reply.bulk(argument.token);
        }
        if (flags > 0) {
            reply.bulk("flags");
            reply.set(flags);
            if (argument.optional) reply.simple("optional");
            if (argument.multiple) reply.simple("multiple");
        }
        if (!argument.parts.empty()) {
            reply.bulk("arguments");
            replyArguments(reply, argument.parts);
        }
    }
}

void replyDocs(ReplyWriter& reply, const Engine::Registered& command) {
    const auto arguments = SyntaxParser(command.spec.syntax).sequence();
    reply.map(arguments.empty() ? 3 : 4);
    reply.bulk("summary");
    reply.bulk(command.spec.summary);
    reply.bulk("since");
    reply.bulk("1.0.0");
    reply.bulk("group");
    reply.bulk(command.group);
    if (arguments.empty()) return;
    reply.bulk("arguments");
    replyArguments(reply, arguments);
}

// Where the keys are: first position, last position (negative counts from the
// end) and the distance between two keys.
struct KeyPositions {
    std::int64_t first = 0, last = 0, step = 0;
};

KeyPositions keyPositions(std::string_view syntax) {
    KeyPositions keys;
    std::int64_t position = 1;
    const auto arguments = SyntaxParser(syntax).sequence();
    for (std::size_t i = 0; i < arguments.size() && !arguments[i].optional; ++i, ++position) {
        const Argument& argument = arguments[i];
        const bool isBlock = argument.type == "block" && !argument.parts.empty();
        const bool isKey = (argument.type == "key" && argument.token.empty()) ||
                           (isBlock && argument.parts[0].type == "key");
        if (argument.name == "numkeys" || (!isKey && keys.first > 0)) break;
        if (!isKey) continue;
        if (keys.first == 0) keys.first = position;
        keys.last = argument.multiple ? -static_cast<std::int64_t>(arguments.size() - i) : position;
        keys.step = isBlock ? static_cast<std::int64_t>(argument.parts.size()) : 1;
        if (argument.multiple) break;
    }
    return keys;
}

void replyInfo(ReplyWriter& reply, const CommandSpec& spec) {
    std::vector<std::string_view> flags{spec.flags & kWrite ? "write" : "readonly"};
    if (spec.flags & kGrows) flags.push_back("denyoom");
    if (spec.flags & kAdmin) flags.push_back("admin");
    if (spec.flags & kWhileSubscribed) flags.push_back("pubsub");
    if (spec.flags & kBeforeAuth) flags.push_back("no_auth");
    const KeyPositions keys = keyPositions(spec.syntax);
    reply.array(10);
    reply.bulk(spec.name);
    reply.integer(spec.arity);
    reply.set(flags.size());
    for (const auto flag : flags) reply.simple(flag);
    reply.integer(keys.first);
    reply.integer(keys.last);
    reply.integer(keys.step);
    reply.set(0);    // access categories
    reply.array(0);  // tips
    reply.array(0);  // key specifications
    reply.array(0);  // subcommands
}

}  // namespace

void commandCommand(Command& c) {
    auto& all = c.engine.commands();
    const std::string action = c.args.size() > 1 ? toLower(c.args[1].substr(0, 128)) : "info";
    if (action == "count" && c.args.size() == 2) return c.reply.integer(all.size());
    if (action == "list" && c.args.size() == 2) {
        c.reply.array(all.size());
        return all.forEach([&](const auto& entry) { c.reply.bulk(entry.key); });
    }
    if (action != "info" && action != "docs") {
        return void(c.fail("ERR unknown subcommand '" + action + "'. Try COMMAND DOCS."));
    }

    std::vector<Engine::Registered*> wanted;
    if (c.args.size() <= 2) {
        all.forEach([&](auto& entry) { wanted.push_back(&entry.value); });
    } else {
        for (const auto name : c.args.subspan(2)) {
            auto* entry = all.find(toLower(name));
            if (entry || action == "info") wanted.push_back(entry ? &entry->value : nullptr);
        }
    }
    if (action == "info") {
        c.reply.array(wanted.size());
        for (const auto* command : wanted) command ? replyInfo(c.reply, command->spec) : c.reply.null();
        return;
    }
    c.reply.map(wanted.size());
    for (const auto* command : wanted) {
        c.reply.bulk(command->spec.name);
        replyDocs(c.reply, *command);
    }
}

}  // namespace mr
