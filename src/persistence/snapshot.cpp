#include "persistence/snapshot.hpp"

#include <unistd.h>

#include <cerrno>

#include "net/resp.hpp"
#include "util/strings.hpp"

namespace mr {
namespace {

// Collects elements into commands of bounded size, so that loading a huge
// container never needs one huge command.
class Batch {
public:
    Batch(Buffer& out, std::string_view command, std::string_view key) : out_(out), args_{command, key} {}
    ~Batch() { flush(); }
    Batch(const Batch&) = delete;
    Batch& operator=(const Batch&) = delete;

    void add(std::string_view value) { args_.push_back(value); }
    void endElement() {
        if (args_.size() >= kMaxArgs) flush();
    }

private:
    static constexpr std::size_t kMaxArgs = 128;
    void flush() {
        if (args_.size() == 2) return;
        encodeCommand(out_, args_);
        args_.resize(2);
    }

    Buffer& out_;
    std::vector<std::string_view> args_;
};

void encodeObject(Buffer& out, std::string_view key, const Object& object) {
    if (const auto* text = object.get<std::string>()) {
        const std::string_view set[] = {"SET", key, *text};
        encodeCommand(out, set);
    } else if (const auto* list = object.get<List>()) {
        Batch batch(out, "RPUSH", key);
        for (std::size_t i = 0; i < list->size(); ++i) {
            batch.add((*list)[i]);
            batch.endElement();
        }
    } else if (const auto* hash = object.get<Hash>()) {
        Batch batch(out, "HSET", key);
        hash->forEach([&](const Hash::Entry& entry) {
            batch.add(entry.key);
            batch.add(entry.value);
            batch.endElement();
        });
    } else if (const auto* set = object.get<Set>()) {
        Batch batch(out, "SADD", key);
        set->forEach([&](const Set::Entry& entry) {
            batch.add(entry.key);
            batch.endElement();
        });
    } else if (const auto* zset = object.get<ZSet>()) {
        for (auto* node = zset->order().at(0); node; node = node->next()) {
            const std::string score = formatDouble(node->score);
            const std::string_view zadd[] = {"ZADD", key, score, node->member};
            encodeCommand(out, zadd);
        }
    }
}

}  // namespace

bool writeAll(int fd, const char* data, std::size_t size) {
    while (size > 0) {
        const ssize_t n = ::write(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

bool writeSnapshot(const Keyspace& db, int fd) {
    constexpr std::size_t kChunk = 256 * 1024;
    Buffer out;
    bool ok = true;
    const auto drain = [&] {
        ok = ok && writeAll(fd, out.data(), out.size());
        out.clear();
    };
    db.forEachLive([&](const Keyspace::Entry& entry) {
        if (!ok) return;
        encodeObject(out, entry.key, entry.value);
        if (const auto deadline = db.deadline(entry)) {
            const std::string at = std::to_string(*deadline);
            const std::string_view expire[] = {"PEXPIREAT", entry.key, at};
            encodeCommand(out, expire);
        }
        if (out.size() >= kChunk) drain();
    });
    drain();
    return ok;
}

}  // namespace mr
