#pragma once

#include <sys/types.h>

#include <string>

#include "core/keyspace.hpp"

namespace mr {

// Writes the dataset to a file while the server keeps working: a forked child
// does it from its copy-on-write view of memory.
class BackgroundSnapshot {
public:
    enum class Status { Idle, Running, Written, Failed };

    explicit BackgroundSnapshot(std::string path) : path_(std::move(path)) {}
    ~BackgroundSnapshot() { cancel(); }
    BackgroundSnapshot(const BackgroundSnapshot&) = delete;
    BackgroundSnapshot& operator=(const BackgroundSnapshot&) = delete;

    // Returns false if one is running already or fork fails (see errno).
    bool start(const Keyspace& db);
    bool running() const { return child_ > 0; }
    // Written and Failed are reported once. The file is synced to disk.
    Status poll();
    void cancel();

    const std::string& path() const { return path_; }
    pid_t child() const { return child_; }

private:
    std::string path_;
    pid_t child_ = -1;
};

}  // namespace mr
