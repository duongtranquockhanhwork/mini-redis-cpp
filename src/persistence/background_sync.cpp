#include "persistence/background_sync.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>

namespace mr {

BackgroundSync::~BackgroundSync() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_one();
    thread_.join();
}

bool BackgroundSync::request(int fd) {
    if (busy_) return false;
    UniqueFd copy(::fcntl(fd, F_DUPFD_CLOEXEC, 0));
    if (!copy) return false;
    busy_ = true;
    {
        const std::lock_guard lock(mutex_);
        pending_ = std::move(copy);
    }
    wake_.notify_one();
    return true;
}

void BackgroundSync::run() {
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [this] { return stopping_ || pending_; });
        if (!pending_) return;
        const UniqueFd fd = std::move(pending_);
        lock.unlock();
        if (::fdatasync(fd.get()) != 0) {
            int none = 0;
            error_.compare_exchange_strong(none, errno);
        }
        busy_ = false;
        lock.lock();
    }
}

}  // namespace mr
