// Real ProcessRunner for Linux/macOS.
//
// Uses posix_spawn with an explicit argv array: no shell, no quoting, no
// interpolation of user input. stdout/stderr are drained through pipes
// into bounded buffers (maxCapturedBytes); extra output is discarded so
// diagnostics cannot fill the disk. The child is waited on with
// waitpid(..., WNOHANG) against a deadline; on timeout it receives
// SIGTERM, then SIGKILL after a short grace period. If the process-group
// leader exits after SIGTERM, remaining group members are SIGKILL'd
// rather than left running. A spawn failure (posix_spawn error) is
// reported via ProcessResult::spawnFailed, distinct from a nonzero exit
// code.
#include "yt2mp3_core.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <string>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
extern char** environ;
}

namespace yt2mp3 {

namespace {

struct Fd {
    int fd = -1;

    Fd() = default;
    explicit Fd(int f) : fd(f) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd(other.fd) { other.fd = -1; }
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            reset();
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    ~Fd() { reset(); }

    void reset() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
    int get() const { return fd; }
};

struct SpawnFileActions {
    posix_spawn_file_actions_t actions{};
    bool ok = false;

    SpawnFileActions() { ok = ::posix_spawn_file_actions_init(&actions) == 0; }
    SpawnFileActions(const SpawnFileActions&) = delete;
    SpawnFileActions& operator=(const SpawnFileActions&) = delete;
    ~SpawnFileActions() {
        if (ok)
            ::posix_spawn_file_actions_destroy(&actions);
    }
};

struct SpawnAttrs {
    posix_spawnattr_t attrs{};
    bool ok = false;

    SpawnAttrs() { ok = ::posix_spawnattr_init(&attrs) == 0; }
    SpawnAttrs(const SpawnAttrs&) = delete;
    SpawnAttrs& operator=(const SpawnAttrs&) = delete;
    ~SpawnAttrs() {
        if (ok)
            ::posix_spawnattr_destroy(&attrs);
    }
};

void setCloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0)
        ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

void setNonblock(int fd) {
    int flags = ::fcntl(fd, F_GETFL);
    if (flags >= 0)
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

bool makePipe(Fd& readEnd, Fd& writeEnd) {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0)
        return false;
    setCloexec(fds[0]);
    setCloexec(fds[1]);
    setNonblock(fds[0]);
    readEnd = Fd(fds[0]);
    writeEnd = Fd(fds[1]);
    return true;
}

void drainPipe(int fd, std::string& out, std::size_t maxBytes) {
    if (fd < 0)
        return;
    char buffer[4096];
    for (;;) {
        ssize_t got = ::read(fd, buffer, sizeof(buffer));
        if (got > 0) {
            if (out.size() < maxBytes) {
                const std::size_t room = maxBytes - out.size();
                const std::size_t take =
                    std::min(static_cast<std::size_t>(got), room);
                out.append(buffer, take);
            }
            continue;
        }
        if (got == 0)
            break;
        if (errno == EINTR)
            continue;
        break;
    }
}

void writeAll(const std::filesystem::path& path, const std::string& data) {
    int fd =
        ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    const char* cursor = data.data();
    std::size_t left = data.size();
    while (left > 0) {
        ssize_t wrote = ::write(fd, cursor, left);
        if (wrote <= 0)
            break;
        cursor += wrote;
        left -= static_cast<std::size_t>(wrote);
    }
    ::close(fd);
}

void signalGroup(pid_t pid, int sig, bool leaderAlive) {
    if (::kill(-pid, sig) != 0 && leaderAlive)
        ::kill(pid, sig);
}

}  // namespace

ProcessResult PosixProcessRunner::run(const ProcessRequest& request) {
    ProcessResult result;
    if (request.argv.empty() || request.argv[0].empty()) {
        result.spawnFailed = true;
        return result;
    }

    // Build a NULL-terminated argv of stable C strings.
    std::vector<std::string> argvStorage(request.argv.begin(),
                                         request.argv.end());
    std::vector<char*> argv;
    argv.reserve(argvStorage.size() + 1);
    for (auto& entry : argvStorage)
        argv.push_back(entry.data());
    argv.push_back(nullptr);

    Fd outRead, outWrite, errRead, errWrite;
    if (!makePipe(outRead, outWrite) || !makePipe(errRead, errWrite)) {
        result.spawnFailed = true;
        return result;
    }

    Fd fdIn;
    if (request.stdinDevNull) {
        int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            result.spawnFailed = true;
            return result;
        }
        fdIn = Fd(fd);
    }

    SpawnFileActions fileActions;
    if (!fileActions.ok) {
        result.spawnFailed = true;
        return result;
    }
    SpawnAttrs attrs;
    if (!attrs.ok) {
        result.spawnFailed = true;
        return result;
    }
    // A new process group lets the parent signal the whole tree if a tool
    // forks helpers. The SETPGROUP flag is required: without it glibc
    // silently ignores setpgroup and the child stays in our group, so
    // kill(-pid) would signal the wrong group (verified empirically).
    ::posix_spawnattr_setflags(&attrs.attrs, POSIX_SPAWN_SETPGROUP);
    ::posix_spawnattr_setpgroup(&attrs.attrs, 0);
    if (fdIn.get() >= 0)
        ::posix_spawn_file_actions_adddup2(&fileActions.actions, fdIn.get(),
                                           STDIN_FILENO);
    ::posix_spawn_file_actions_adddup2(&fileActions.actions, outWrite.get(),
                                       STDOUT_FILENO);
    ::posix_spawn_file_actions_adddup2(&fileActions.actions, errWrite.get(),
                                       STDERR_FILENO);
    ::posix_spawn_file_actions_addclose(&fileActions.actions, outRead.get());
    ::posix_spawn_file_actions_addclose(&fileActions.actions, errRead.get());
    if (outWrite.get() != STDOUT_FILENO) {
        ::posix_spawn_file_actions_addclose(&fileActions.actions,
                                            outWrite.get());
    }
    if (errWrite.get() != STDERR_FILENO) {
        ::posix_spawn_file_actions_addclose(&fileActions.actions,
                                            errWrite.get());
    }
    if (fdIn.get() >= 0 && fdIn.get() != STDIN_FILENO) {
        ::posix_spawn_file_actions_addclose(&fileActions.actions, fdIn.get());
    }
    if (!request.workingDirectory.empty()) {
        ::posix_spawn_file_actions_addchdir_np(
            &fileActions.actions, request.workingDirectory.c_str());
    }

    pid_t pid = -1;
    int spawnErr = ::posix_spawn(&pid, argv[0], &fileActions.actions,
                                 &attrs.attrs, argv.data(), environ);
    outWrite.reset();
    errWrite.reset();
    fdIn.reset();

    if (spawnErr != 0) {
        result.spawnFailed = true;
        return result;
    }

    std::string capturedOut;
    std::string capturedErr;
    auto drain = [&]() {
        drainPipe(outRead.get(), capturedOut, request.maxCapturedBytes);
        drainPipe(errRead.get(), capturedErr, request.maxCapturedBytes);
    };

    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(request.timeoutMs);
    int status = 0;
    bool reaped = false;
    bool sentTerm = false;
    bool sentKill = false;
    bool aborted = false;
    auto termDeadline = deadline;
    while (!reaped) {
        drain();
        pid_t waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == pid) {
            reaped = true;
            // The leader may have exited on SIGTERM while a helper that
            // ignores SIGTERM is still in the group. Finish termination
            // rather than treating the leader's death as cleanup.
            if (sentTerm) {
                signalGroup(pid, SIGKILL, /*leaderAlive=*/false);
                sentKill = true;
            }
            break;
        }
        if (waited < 0 && errno != EINTR) {
            reaped = true;
            if (sentTerm)
                signalGroup(pid, SIGKILL, /*leaderAlive=*/false);
            break;
        }
        auto now = std::chrono::steady_clock::now();
        // The onProgress hook is checked first: an over-cap workspace
        // should be stopped even if the deadline has not been hit yet.
        if (!sentTerm && request.onProgress && !request.onProgress()) {
            signalGroup(pid, SIGTERM, /*leaderAlive=*/true);
            aborted = true;
            sentTerm = true;
            termDeadline = now + std::chrono::milliseconds(2000);
        } else if (!sentTerm && now >= deadline) {
            signalGroup(pid, SIGTERM, /*leaderAlive=*/true);
            sentTerm = true;
            termDeadline = now + std::chrono::milliseconds(2000);
        } else if (sentTerm && !sentKill && now >= termDeadline) {
            signalGroup(pid, SIGKILL, /*leaderAlive=*/true);
            sentKill = true;
        }
        ::usleep(10 * 1000);  // 10 ms poll
    }
    if (!reaped) {
        // Last resort: blocking wait so the child is never abandoned.
        ::waitpid(pid, &status, 0);
    }
    if (sentTerm)
        signalGroup(pid, SIGKILL, /*leaderAlive=*/false);
    drain();

    result.timedOut = sentTerm && !aborted;
    result.aborted = aborted;
    if (WIFEXITED(status)) {
        result.exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.exitCode = 128 + WTERMSIG(status);
    } else {
        result.exitCode = -1;
    }
    result.stdoutCaptured = std::move(capturedOut);
    result.stderrCaptured = std::move(capturedErr);

    if (!request.diagnosticsDirectory.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(request.diagnosticsDirectory, ec);
        writeAll(request.diagnosticsDirectory / "stdout.log",
                 result.stdoutCaptured);
        writeAll(request.diagnosticsDirectory / "stderr.log",
                 result.stderrCaptured);
    }
    return result;
}

}  // namespace yt2mp3
