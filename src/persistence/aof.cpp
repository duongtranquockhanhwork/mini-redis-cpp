#include "persistence/aof.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>

#include "core/engine.hpp"
#include "persistence/snapshot.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

namespace mr {
namespace {

constexpr int kFileMode = 0644;

// A rename or a new file is only durable once its directory is synced too.
bool syncDirectoryOf(const std::string& path) {
    const std::size_t slash = path.rfind('/');
    const std::string directory = slash == std::string::npos ? "." : path.substr(0, slash + 1);
    const UniqueFd fd(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    return fd && ::fsync(fd.get()) == 0;
}

// Two servers appending to one file would destroy it. The kernel drops the lock when the last descriptor is
// closed, so a crash never leaves a stale one behind.
bool lockFile(int fd) { return ::flock(fd, LOCK_EX | LOCK_NB) == 0; }

// Whether path still names the open file; a rewrite replaces it by renaming.
bool isCurrent(int fd, const std::string& path) {
    struct stat open {};
    struct stat named {};
    return ::fstat(fd, &open) == 0 && ::stat(path.c_str(), &named) == 0 && open.st_ino == named.st_ino &&
           open.st_dev == named.st_dev;
}

}  // namespace

Aof::Aof(std::string path, const Config& config) : path_(std::move(path)), config_(config) {}

Aof::~Aof() {
    if (rewriting()) {
        ::kill(child_, SIGKILL);
        ::waitpid(child_, nullptr, 0);
        ::unlink(tempPath().c_str());
    }
}

std::string Aof::lastError() const {
    const int error = writeError_ != 0 ? writeError_ : sync_.error();
    return error != 0 ? std::strerror(error) : "";
}

Aof::LoadResult Aof::load(Engine& engine) {
    LoadResult result;
    const auto failed = [&](const std::string& what) {
        result.error = what + " " + path_ + ": " + std::strerror(errno);
        return result;
    };
    const bool existed = ::access(path_.c_str(), F_OK) == 0;
    do {
        // Not O_APPEND: the offset is tracked here so a failed write can be undone.
        file_ = UniqueFd(::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, kFileMode));
        if (!file_) return failed("cannot open");
        if (!lockFile(file_.get())) {
            result.error = path_ + " is in use by another server";
            return result;
        }
    } while (!isCurrent(file_.get(), path_));
    ::unlink(tempPath().c_str());  // left over from a crash during a rewrite
    if (!existed && !syncDirectoryOf(path_)) return failed("cannot sync directory of");

    RespParser parser(/*allowInline=*/false);
    LogReader log(engine);
    std::uint64_t bytesRead = 0;
    std::uint64_t completeBytes = 0;  // up to the last command outside a transaction
    engine.db().setExpiryMode(ExpiryMode::Ignore);
    for (;;) {
        constexpr std::size_t kChunk = 1024 * 1024;
        char* space = parser.input().prepare(kChunk);
        const ssize_t n = ::read(file_.get(), space, kChunk);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return failed("cannot read");
        parser.input().commit(static_cast<std::size_t>(n));
        bytesRead += static_cast<std::uint64_t>(n);

        RespParser::Status status;
        for (;;) {
            status = parser.next();
            if (!log.insideTransaction()) completeBytes = parser.consumedBytes();
            if (status != RespParser::Status::Ready) break;
            const std::string error = log.apply(parser.args());
            if (!error.empty()) {
                result.error =
                    path_ + ": command " + std::to_string(result.commands + 1) + " failed: " + error;
                return result;
            }
            ++result.commands;
        }
        if (status == RespParser::Status::Error) {
            result.error = path_ + " is damaged after byte " + std::to_string(parser.consumedBytes()) + " (" +
                           parser.error() + "). Refusing to start: fix or remove the file first.";
            return result;
        }
        if (n == 0) break;
    }
    engine.db().setExpiryMode(ExpiryMode::Remove);

    size_ = baseSize_ = completeBytes;
    result.truncatedBytes = bytesRead - size_;
    if (result.truncatedBytes > 0 && ::ftruncate(file_.get(), static_cast<off_t>(size_)) != 0) {
        return failed("cannot truncate");
    }
    if (::lseek(file_.get(), static_cast<off_t>(size_), SEEK_SET) < 0) return failed("cannot seek");
    result.ok = true;
    return result;
}

void Aof::append(std::string_view encodedCommands) {
    buffer_.append(encodedCommands);
    if (rewriting()) rewriteDiff_.append(encodedCommands);
}

bool Aof::flush() {
    const bool always = config_.fsync == FsyncPolicy::Always;
    if (!buffer_.empty()) {
        if (!writeAll(file_.get(), buffer_.data(), buffer_.size())) {
            const int error = errno;
            if (writeError_ == 0) logLine(std::string("AOF write failed: ") + std::strerror(error));
            writeError_ = error;
            // Remove the partial tail so the file stays a sequence of whole
            // commands, keep the buffer, and try again on the next tick.
            if (::ftruncate(file_.get(), static_cast<off_t>(size_)) != 0 ||
                ::lseek(file_.get(), static_cast<off_t>(size_), SEEK_SET) < 0) {
                logLine(std::string("AOF cleanup failed: ") + std::strerror(errno));
                return false;
            }
            return !always;
        }
        if (writeError_ != 0) logLine("AOF writes work again");
        writeError_ = 0;
        size_ += buffer_.size();
        buffer_.clear();
        unsynced_ = true;
        if (always) {
            if (::fdatasync(file_.get()) != 0) {
                logLine(std::string("AOF sync failed: ") + std::strerror(errno));
                return false;
            }
            unsynced_ = false;
        }
    }
    maybeSync();
    return true;
}

void Aof::maybeSync() {
    if (!unsynced_ || config_.fsync == FsyncPolicy::Never) return;
    const std::int64_t now = unixMillis();
    // now < lastSync_ means the wall clock was set back.
    if (now - lastSync_ < 1000 && now >= lastSync_) return;
    if (!sync_.request(file_.get())) return;  // previous one still running
    lastSync_ = now;
    unsynced_ = false;
}

bool Aof::close() {
    if (!flush() || !buffer_.empty()) return false;
    return ::fdatasync(file_.get()) == 0;
}

bool Aof::startRewrite(Keyspace& db) {
    if (rewriting()) return false;
    const pid_t parent = ::getpid();
    const pid_t child = ::fork();
    if (child < 0) {
        logLine(std::string("cannot fork for AOF rewrite: ") + std::strerror(errno));
        return false;
    }
    if (child == 0) {
        // Let go of the listening socket and never outlive the server;
        // otherwise a server killed now could not be restarted right away.
        ::close_range(3, ~0U, 0);
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() != parent) ::_exit(1);  // it died before prctl
        const UniqueFd out(::open(tempPath().c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, kFileMode));
        const bool ok = out && writeSnapshot(db, out.get()) && ::fsync(out.get()) == 0;
        // _exit: skip destructors and buffers that belong to the parent.
        ::_exit(ok ? 0 : 1);
    }
    child_ = child;
    logLine("AOF rewrite started by pid " + std::to_string(child));
    return true;
}

void Aof::tick(Keyspace& db) {
    if (rewriting()) finishRewrite();
    if (rewriting() || config_.rewritePercentage == 0 || size_ < config_.rewriteMinSize) return;
    const std::uint64_t threshold = baseSize_ + baseSize_ / 100 * config_.rewritePercentage;
    const std::int64_t now = unixMillis();
    if (size_ >= threshold && now >= nextAutoRewrite_) {
        nextAutoRewrite_ = now + 10'000;  // back off if rewrites keep failing
        startRewrite(db);
    }
}

void Aof::finishRewrite() {
    int status = 0;
    const pid_t done = ::waitpid(child_, &status, WNOHANG);
    if (done == 0) return;
    child_ = -1;
    const std::uint64_t before = size_;
    const bool written = done > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (written && installRewrite()) {
        ++rewrites_;
        logLine("AOF rewrite finished: " + formatMemory(before) + " -> " + formatMemory(size_));
    } else {
        logLine("AOF rewrite failed, keeping the current file");
        ::unlink(tempPath().c_str());
    }
    rewriteDiff_.clear();
}

// Adds what happened since the fork and atomically replaces the old file.
// Until rename() returns, a crash leaves the old, complete file in place.
bool Aof::installRewrite() {
    UniqueFd fresh(::open(tempPath().c_str(), O_RDWR | O_CLOEXEC));
    if (!fresh || !lockFile(fresh.get()) || ::lseek(fresh.get(), 0, SEEK_END) < 0) return false;
    if (!writeAll(fresh.get(), rewriteDiff_.data(), rewriteDiff_.size())) return false;
    if (::fdatasync(fresh.get()) != 0) return false;
    const off_t size = ::lseek(fresh.get(), 0, SEEK_CUR);
    if (size < 0 || ::rename(tempPath().c_str(), path_.c_str()) != 0) return false;
    syncDirectoryOf(path_);

    file_ = std::move(fresh);
    size_ = baseSize_ = static_cast<std::uint64_t>(size);
    // Unwritten commands are in the diff as well; writing them again would
    // apply them twice. The new file is complete, so old errors are moot.
    buffer_.clear();
    unsynced_ = false;
    writeError_ = 0;
    sync_.clearError();
    return true;
}

}  // namespace mr
