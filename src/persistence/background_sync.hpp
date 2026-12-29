#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "util/unique_fd.hpp"

namespace mr {

// The only other thread in the program. fdatasync can take tens of
// milliseconds on a busy disk, so appendfsync=everysec must not run it on the
// event loop.
class BackgroundSync {
public:
    BackgroundSync() : thread_([this] { run(); }) {}
    ~BackgroundSync();

    // Syncs a duplicate of fd, so the caller may close or replace its own at
    // any time. Returns false if the previous sync is still running.
    bool request(int fd);

    // errno of the first failed sync, or 0. Sticky: after a failed fsync the
    // kernel may drop the dirty pages, so a later success proves nothing.
    int error() const { return error_.load(); }
    void clearError() { error_ = 0; }

private:
    void run();

    std::mutex mutex_;
    std::condition_variable wake_;
    UniqueFd pending_;
    bool stopping_ = false;
    std::atomic<bool> busy_{false};
    std::atomic<int> error_{0};
    std::thread thread_;  // last: starts after everything above exists
};

}  // namespace mr
