// Real ProcessRunner for Linux/macOS.
//
// Uses posix_spawn with an explicit argv array: no shell, no quoting, no
// interpolation of user input. stdout/stderr are redirected to anonymous
// temp files (open_memstream is not used; pipes risk blocking if the
// child writes more than the pipe buffer while we wait). The child is
// waited on with waitpid(..., WNOHANG) against a deadline; on timeout it
// receives SIGTERM, then SIGKILL after a short grace period, and is
// always reaped. A spawn failure (posix_spawn error) is reported via
// ProcessResult::spawnFailed, distinct from a nonzero exit code.
#include "yt2mp3_core.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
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

std::atomic<unsigned long long> g_diagCounter{0};

std::string readCapped(const std::string& path, std::size_t maxBytes) {
    std::string out;
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return out;
    char buffer[8192];
    std::size_t remaining = maxBytes;
    while (remaining > 0) {
        std::size_t want =
            remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        ssize_t got = ::read(fd, buffer, want);
        if (got <= 0)
            break;
        out.append(buffer, static_cast<std::size_t>(got));
        remaining -= static_cast<std::size_t>(got);
    }
    ::close(fd);
    return out;
}

struct SpawnFileAction {
    pid_t pid = -1;
    int fdIn = -1;
    int fdOut = -1;
    int fdErr = -1;
};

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

    // Diagnostic files for the child's stdout/stderr. When the caller
    // supplies a diagnostics directory (the service points it at the job
    // workspace) the files live there: they count toward the workspace
    // size cap and are removed with the workspace. Otherwise they go in
    // the private temp directory and the runner deletes them before
    // returning, on every path including spawn failure.
    std::filesystem::path outPath;
    std::filesystem::path errPath;
    bool callerOwnsDiagnostics = !request.diagnosticsDirectory.empty();
    if (callerOwnsDiagnostics) {
        std::error_code ec;
        std::filesystem::create_directories(request.diagnosticsDirectory, ec);
        outPath = request.diagnosticsDirectory / "stdout.log";
        errPath = request.diagnosticsDirectory / "stderr.log";
    } else {
        std::error_code ec;
        std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        if (ec)
            base = "/tmp";
        outPath = base / ("yt2mp3-out-" + std::to_string(::getpid()) + "-" +
                          std::to_string(++g_diagCounter) + ".log");
        errPath = base / ("yt2mp3-err-" + std::to_string(::getpid()) + "-" +
                          std::to_string(g_diagCounter) + ".log");
    }

    int fdOut =
        ::open(outPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    int fdErr =
        ::open(errPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    auto cleanupRunnerDiagnostics = [&]() {
        if (callerOwnsDiagnostics)
            return;  // workspace cleanup owns them
        std::error_code ec;
        std::filesystem::remove(outPath, ec);
        std::filesystem::remove(errPath, ec);
    };
    if (fdOut < 0 || fdErr < 0) {
        if (fdOut >= 0)
            ::close(fdOut);
        if (fdErr >= 0)
            ::close(fdErr);
        cleanupRunnerDiagnostics();
        result.spawnFailed = true;
        return result;
    }

    // stdin is /dev/null by default so no tool can block on a prompt.
    int fdIn = -1;
    if (request.stdinDevNull) {
        fdIn = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fdIn < 0) {
            ::close(fdOut);
            ::close(fdErr);
            cleanupRunnerDiagnostics();
            result.spawnFailed = true;
            return result;
        }
    }

    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) {
        ::close(fdIn);
        ::close(fdOut);
        ::close(fdErr);
        cleanupRunnerDiagnostics();
        result.spawnFailed = true;
        return result;
    }
    posix_spawnattr_t attrs;
    if (::posix_spawnattr_init(&attrs) != 0) {
        ::posix_spawn_file_actions_destroy(&actions);
        ::close(fdIn);
        ::close(fdOut);
        ::close(fdErr);
        cleanupRunnerDiagnostics();
        result.spawnFailed = true;
        return result;
    }
    // A new process group lets the parent signal the whole tree if a tool
    // forks helpers. The SETPGROUP flag is required: without it glibc
    // silently ignores setpgroup and the child stays in our group, so
    // kill(-pid) would signal the wrong group (verified empirically).
    ::posix_spawnattr_setflags(&attrs, POSIX_SPAWN_SETPGROUP);
    ::posix_spawnattr_setpgroup(&attrs, 0);
    ::posix_spawn_file_actions_adddup2(&actions, fdIn, STDIN_FILENO);
    ::posix_spawn_file_actions_adddup2(&actions, fdOut, STDOUT_FILENO);
    ::posix_spawn_file_actions_adddup2(&actions, fdErr, STDERR_FILENO);
    if (!request.workingDirectory.empty()) {
        ::posix_spawn_file_actions_addchdir_np(
            &actions, request.workingDirectory.c_str());
    }

    pid_t pid = -1;
    int spawnErr =
        ::posix_spawn(&pid, argv[0], &actions, &attrs, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::posix_spawnattr_destroy(&attrs);
    ::close(fdIn);
    ::close(fdOut);
    ::close(fdErr);

    if (spawnErr != 0) {
        cleanupRunnerDiagnostics();
        result.spawnFailed = true;
        return result;
    }

    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(request.timeoutMs);
    int status = 0;
    bool reaped = false;
    bool sentTerm = false;
    bool sentKill = false;
    bool aborted = false;
    auto termDeadline = deadline;
    while (!reaped) {
        pid_t waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == pid) {
            reaped = true;
            break;
        }
        if (waited < 0 && errno != EINTR)
            break;  // child vanished; treat as reaped
        auto now = std::chrono::steady_clock::now();
        // The onProgress hook is checked first: an over-cap workspace
        // should be stopped even if the deadline has not been hit yet.
        if (!sentTerm && request.onProgress && !request.onProgress()) {
            if (::kill(-pid, SIGTERM) != 0) {
                ::kill(pid, SIGTERM);  // fallback: group not usable
            }
            aborted = true;
            sentTerm = true;
            termDeadline = now + std::chrono::milliseconds(2000);
        } else if (!sentTerm && now >= deadline) {
            if (::kill(-pid, SIGTERM) != 0) {
                ::kill(pid, SIGTERM);  // fallback: group not usable
            }
            sentTerm = true;
            termDeadline = now + std::chrono::milliseconds(2000);
        } else if (sentTerm && !sentKill && now >= termDeadline) {
            if (::kill(-pid, SIGKILL) != 0) {
                ::kill(pid, SIGKILL);
            }
            sentKill = true;
        }
        ::usleep(10 * 1000);  // 10 ms poll
    }
    if (!reaped) {
        // Last resort: blocking wait so the child is never abandoned.
        ::waitpid(pid, &status, 0);
    }

    result.timedOut = sentTerm && !aborted;
    result.aborted = aborted;
    if (WIFEXITED(status)) {
        result.exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.exitCode = 128 + WTERMSIG(status);
    } else {
        result.exitCode = -1;
    }
    result.stdoutCaptured =
        readCapped(outPath.string(), request.maxCapturedBytes);
    result.stderrCaptured =
        readCapped(errPath.string(), request.maxCapturedBytes);
    cleanupRunnerDiagnostics();
    return result;
}

}  // namespace yt2mp3
