#pragma once

#include <cstdint>
#include <string>

#include "core/config.hpp"
#include "persistence/background_snapshot.hpp"
#include "persistence/background_sync.hpp"
#include "util/buffer.hpp"
#include "util/unique_fd.hpp"

namespace mr {

class Engine;

// Append-only file: every change to the dataset, as the command that made it.
//
// append() only fills a buffer. The server calls flush() once per event loop
// round, before any reply of that round is sent, so a client never sees an
// acknowledgement for a write that has not reached the file.
class Aof {
public:
    Aof(std::string path, const Config& config);
    Aof(const Aof&) = delete;
    Aof& operator=(const Aof&) = delete;

    struct LoadResult {
        bool ok = false;
        std::uint64_t commands = 0;
        std::uint64_t truncatedBytes = 0;
        std::string error;
    };
    // Replays the file and opens it for appending. A command or a transaction
    // cut off at the end of the file (crash in the middle of a write) is
    // dropped. Damage anywhere else is an error: guessing could silently lose
    // good data behind it.
    LoadResult load(Engine& engine);

    void append(std::string_view encodedCommands);
    // Writes the buffer and syncs as configured. Returns false if durability
    // was promised (appendfsync always) but cannot be delivered; the server
    // must then stop instead of acknowledging.
    [[nodiscard]] bool flush();
    // Final flush and sync on shutdown.
    bool close();

    // False after a write or sync error. The engine then refuses writes.
    bool healthy() const { return writeError_ == 0 && sync_.error() == 0; }
    std::string lastError() const;

    // Rewrites the log as the shortest one that produces the current dataset.
    bool startRewrite(const Keyspace& db);
    bool rewriting() const { return snapshot_.running(); }
    // Periodic work: pending syncs, finished children, automatic rewrites.
    void tick(const Keyspace& db);
    bool needsTick() const { return rewriting() || unsynced_ || !buffer_.empty() || !healthy(); }

    std::uint64_t size() const { return size_; }
    std::uint64_t baseSize() const { return baseSize_; }
    std::uint64_t rewriteCount() const { return rewrites_; }
    std::size_t bufferedCapacity() const { return buffer_.capacity() + rewriteDiff_.capacity(); }

private:
    void maybeSync();
    void finishRewrite();
    bool installRewrite();

    std::string path_;
    const Config& config_;
    UniqueFd file_;
    BackgroundSync sync_;

    Buffer buffer_;  // appended but not written yet
    BackgroundSnapshot snapshot_;
    Buffer rewriteDiff_;  // everything appended since the snapshot began

    std::uint64_t size_ = 0;      // bytes known to be complete commands
    std::uint64_t baseSize_ = 0;  // size after the last rewrite or load
    std::uint64_t rewrites_ = 0;
    std::int64_t lastSync_ = 0;
    std::int64_t nextAutoRewrite_ = 0;
    bool unsynced_ = false;
    int writeError_ = 0;
};

}  // namespace mr
