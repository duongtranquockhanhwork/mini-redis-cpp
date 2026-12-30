#include "persistence/background_snapshot.hpp"

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>

#include "persistence/snapshot.hpp"
#include "util/unique_fd.hpp"

namespace mr {

bool BackgroundSnapshot::start(const Keyspace& db) {
    if (running()) return false;
    int ends[2];
    if (::pipe2(ends, O_CLOEXEC) != 0) return false;
    const UniqueFd childHasSockets(ends[0]);
    UniqueFd held(ends[1]);
    const pid_t parent = ::getpid();
    const pid_t child = ::fork();
    if (child < 0) return false;
    if (child == 0) {
        // Let go of the sockets and never outlive the server; otherwise a
        // server killed now could not be restarted right away.
        ::close_range(3, ~0U, 0);
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() != parent) ::_exit(1);  // it died before prctl
        const UniqueFd out(::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644));
        const bool ok = out && writeSnapshot(db, out.get()) && ::fsync(out.get()) == 0;
        // _exit: skip destructors and buffers that belong to the parent.
        ::_exit(ok ? 0 : 1);
    }
    child_ = child;
    // The child begins with a copy of every descriptor. As long as it holds the
    // socket of a client, closing that socket here neither ends the connection
    // nor takes it out of epoll, which would go on reporting events for a client
    // that no longer exists. So wait for the end of the pipe, which comes when
    // the child has closed them all: a fraction of a millisecond.
    held.reset();
    char nothing;
    while (::read(childHasSockets.get(), &nothing, 1) < 0 && errno == EINTR) {
    }
    return true;
}

BackgroundSnapshot::Status BackgroundSnapshot::poll() {
    if (!running()) return Status::Idle;
    int status = 0;
    const pid_t done = ::waitpid(child_, &status, WNOHANG);
    if (done == 0) return Status::Running;
    child_ = -1;
    if (done > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0) return Status::Written;
    ::unlink(path_.c_str());
    return Status::Failed;
}

void BackgroundSnapshot::cancel() {
    if (!running()) return;
    ::kill(child_, SIGKILL);
    ::waitpid(child_, nullptr, 0);
    child_ = -1;
    ::unlink(path_.c_str());
}

}  // namespace mr
