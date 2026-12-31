// Real-process tests for PosixProcessRunner, using /bin/sh, /bin/sleep
// and /bin/echo. Verifies exit codes, spawn failure, bounded capture,
// deadline termination with reaping, process-group cleanup, and PATH
// resolution to absolute tool paths.
#include "yt2mp3_core.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <unistd.h>

namespace {

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& label) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << label << "\n";
    }
}

struct CwdGuard {
    std::filesystem::path old;
    explicit CwdGuard(const std::filesystem::path& next)
        : old(std::filesystem::current_path()) {
        std::filesystem::current_path(next);
    }
    CwdGuard(const CwdGuard&) = delete;
    CwdGuard& operator=(const CwdGuard&) = delete;
    ~CwdGuard() {
        std::error_code ec;
        std::filesystem::current_path(old, ec);
    }
};

struct EnvGuard {
    std::string key;
    std::string oldValue;
    bool hadValue;
    EnvGuard(const char* name, const char* value) : key(name) {
        const char* existing = std::getenv(name);
        hadValue = existing != nullptr;
        if (hadValue)
            oldValue = existing;
        ::setenv(name, value, 1);
    }
    EnvGuard(const EnvGuard&) = delete;
    EnvGuard& operator=(const EnvGuard&) = delete;
    ~EnvGuard() {
        if (hadValue)
            ::setenv(key.c_str(), oldValue.c_str(), 1);
        else
            ::unsetenv(key.c_str());
    }
};

// 0 if the process is gone. Otherwise the kernel state char from
// /proc/<pid>/stat (R/S/D running or sleeping, Z zombie, ...).
char processState(pid_t pid) {
    const std::string path = "/proc/" + std::to_string(pid) + "/stat";
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    char buf[512];
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    const char* rparen = std::strrchr(buf, ')');
    if (rparen == nullptr || rparen[1] == '\0' || rparen[2] == '\0')
        return '?';
    return rparen[2];
}

bool processStillRunning(pid_t pid) {
#if defined(__linux__)
    char state = processState(pid);
    if (state == 0)
        return false;
    return state == 'R' || state == 'S' || state == 'D' || state == 'T';
#else
    for (int i = 0; i < 50; ++i) {
        if (::kill(pid, 0) != 0)
            return false;
        ::usleep(10 * 1000);
    }
    return true;
#endif
}

int countTempLogs() {
    std::error_code ec;
    int count = 0;
    for (auto it = std::filesystem::directory_iterator(
             std::filesystem::temp_directory_path(), ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("yt2mp3-out-", 0) == 0 ||
            name.rfind("yt2mp3-err-", 0) == 0) {
            ++count;
        }
    }
    return count;
}

// Leader of a new process group: fork a helper that ignores SIGTERM and
// holds an exclusive lock, then wait to be killed. Used to prove that
// reaping the leader still SIGKILLs remaining group members.
int runOrphanLeader(const char* lockPath) {
    pid_t child = ::fork();
    if (child < 0)
        return 1;
    if (child == 0) {
        ::signal(SIGTERM, SIG_IGN);
        ::signal(SIGINT, SIG_IGN);
        int fd = ::open(lockPath, O_RDWR | O_CREAT, 0600);
        if (fd < 0)
            _exit(1);
        if (::flock(fd, LOCK_EX) != 0)
            _exit(1);
        std::string pidPath = std::string(lockPath) + ".pid";
        int pidFd = ::open(pidPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (pidFd >= 0) {
            std::string text =
                std::to_string(::getpid()) + " " + std::to_string(::getpgrp());
            ssize_t wrote = ::write(pidFd, text.data(), text.size());
            (void)wrote;
            ::close(pidFd);
        }
        for (;;)
            ::pause();
    }
    int fd = ::open(lockPath, O_RDWR | O_CREAT, 0600);
    if (fd < 0)
        return 1;
    // Wait until the helper holds the lock so the test cannot race.
    for (;;) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            ::flock(fd, LOCK_UN);
            ::usleep(1000);
            continue;
        }
        break;
    }
    ::close(fd);
    for (;;)
        ::pause();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--orphan-leader")
        return runOrphanLeader(argv[2]);

    yt2mp3::PosixProcessRunner runner;

    yt2mp3::ProcessRequest ok;
    ok.argv = {"/bin/sh", "-c", "exit 0"};
    auto okResult = runner.run(ok);
    check(!okResult.spawnFailed && !okResult.timedOut && okResult.exitCode == 0,
          "/bin/sh exit 0 succeeds");

    yt2mp3::ProcessRequest fail;
    fail.argv = {"/bin/sh", "-c", "exit 1"};
    auto failResult = runner.run(fail);
    check(!failResult.spawnFailed && !failResult.timedOut &&
              failResult.exitCode == 1,
          "/bin/sh exit 1 reports 1");

    yt2mp3::ProcessRequest missing;
    missing.argv = {"/nonexistent/yt2mp3-tool-xyz"};
    auto missingResult = runner.run(missing);
    check(missingResult.spawnFailed && !missingResult.timedOut,
          "missing executable is a spawn failure, not an exit code");

    yt2mp3::ProcessRequest echo;
    echo.argv = {"/bin/echo", "hello world", "a; rm -rf /"};
    auto echoResult = runner.run(echo);
    check(echoResult.exitCode == 0, "/bin/echo exits 0");
    check(echoResult.stdoutCaptured.find("hello world") != std::string::npos,
          "stdout captured");
    check(echoResult.stdoutCaptured.find("a; rm -rf /") != std::string::npos,
          "shell metacharacters passed as literal argv");

    yt2mp3::ProcessRequest slow;
    slow.argv = {"/bin/sleep", "30"};
    slow.timeoutMs = 300;
    auto start = std::chrono::steady_clock::now();
    auto slowResult = runner.run(slow);
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();
    check(slowResult.timedOut, "sleep past deadline reports timedOut");
    check(elapsed < 5000, "deadline terminates child promptly (elapsed " +
                              std::to_string(elapsed) + " ms)");

    // A child that ignores SIGTERM must still be killed and reaped.
    yt2mp3::ProcessRequest stubborn;
    stubborn.argv = {"/bin/sh", "-c", "trap '' TERM; sleep 30"};
    stubborn.timeoutMs = 300;
    start = std::chrono::steady_clock::now();
    auto stubbornResult = runner.run(stubborn);
    elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count();
    check(stubbornResult.timedOut, "stubborn child reports timedOut");
    check(elapsed < 8000, "SIGKILL fallback reaps stubborn child (elapsed " +
                              std::to_string(elapsed) + " ms)");

    // onProgress abort: the runner must terminate and reap the child
    // promptly, report aborted (not timedOut), and not wait out the
    // deadline.
    yt2mp3::ProcessRequest abortable;
    abortable.argv = {"/bin/sleep", "30"};
    abortable.timeoutMs = 30000;
    abortable.onProgress = [] { return false; };
    start = std::chrono::steady_clock::now();
    auto abortResult = runner.run(abortable);
    elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count();
    check(abortResult.aborted && !abortResult.timedOut,
          "onProgress=false reports aborted, not timedOut");
    check(elapsed < 5000, "onProgress abort terminates promptly (elapsed " +
                              std::to_string(elapsed) + " ms)");

    // Diagnostic files: a failed spawn must leave nothing behind in the
    // runner's private temp location, and a caller-supplied diagnostics
    // directory receives the child's output.
    {
        const int before = countTempLogs();
        yt2mp3::ProcessRequest spawnFail;
        spawnFail.argv = {"/nonexistent/yt2mp3-tool-abc"};
        auto r = runner.run(spawnFail);
        check(r.spawnFailed, "spawn failure still reported");
        check(countTempLogs() == before,
              "failed spawn leaves no diagnostic files in temp");
    }
    {
        std::filesystem::path diagDir =
            std::filesystem::temp_directory_path() / "yt2mp3-diag-test";
        std::filesystem::remove_all(diagDir);
        yt2mp3::ProcessRequest withDiag;
        withDiag.argv = {"/bin/echo", "diagnostic text"};
        withDiag.diagnosticsDirectory = diagDir;
        auto r = runner.run(withDiag);
        check(r.exitCode == 0, "diagnostics run exits 0");
        check(r.stdoutCaptured.find("diagnostic text") != std::string::npos,
              "stdout captured from diagnostics dir");
        check(std::filesystem::exists(diagDir / "stdout.log"),
              "stdout.log written inside diagnostics dir");
        check(std::filesystem::exists(diagDir / "stderr.log"),
              "stderr.log written inside diagnostics dir");
        std::filesystem::remove_all(diagDir);
    }

    // Capture is bounded while the child is still writing: a noisy
    // process cannot grow unbounded diagnostic storage.
    {
        const int before = countTempLogs();
        yt2mp3::ProcessRequest noisy;
        noisy.argv = {"/bin/sh", "-c",
                      "n=0; while [ $n -lt 20000 ]; do "
                      "echo xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx; "
                      "n=$((n+1)); done"};
        noisy.maxCapturedBytes = 4096;
        noisy.timeoutMs = 10000;
        auto r = runner.run(noisy);
        check(!r.spawnFailed && r.exitCode == 0, "noisy child exits 0");
        check(r.stdoutCaptured.size() <= 4096,
              "stdout capture is bounded to maxCapturedBytes");
        check(countTempLogs() == before,
              "noisy child leaves no unbounded temp diagnostic files");
    }

    // Reaping the process-group leader after SIGTERM must still SIGKILL
    // a helper that ignored SIGTERM.
    {
        std::error_code ec;
        std::filesystem::path tmp =
            std::filesystem::temp_directory_path() /
            ("yt2mp3-orphan-" + std::to_string(::getpid()));
        std::filesystem::remove_all(tmp, ec);
        std::filesystem::create_directories(tmp);
        std::filesystem::path lockPath = tmp / "helper.lock";
        {
            int fd = ::open(lockPath.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
            if (fd >= 0)
                ::close(fd);
        }
        std::error_code absEc;
        std::filesystem::path self = std::filesystem::absolute(argv[0], absEc);
        if (absEc)
            self = argv[0];
        yt2mp3::ProcessRequest orphan;
        orphan.argv = {self.string(), "--orphan-leader", lockPath.string()};
        orphan.timeoutMs = 400;
        start = std::chrono::steady_clock::now();
        auto orphanResult = runner.run(orphan);
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count();
        check(orphanResult.timedOut, "orphan-leader group reports timedOut");
        check(elapsed < 5000,
              "orphan-leader group is cleaned up promptly (elapsed " +
                  std::to_string(elapsed) + " ms)");
        std::string pidInfo;
        {
            int pfd = ::open((lockPath.string() + ".pid").c_str(), O_RDONLY);
            if (pfd >= 0) {
                char buf[64] = {};
                ssize_t n = ::read(pfd, buf, sizeof(buf) - 1);
                if (n > 0)
                    pidInfo.assign(buf, static_cast<std::size_t>(n));
                ::close(pfd);
            }
        }
        check(!pidInfo.empty(), "helper wrote its pid");
        pid_t helperPid = static_cast<pid_t>(std::atoi(pidInfo.c_str()));
        check(helperPid > 0, "helper pid is positive");
        bool helperRunning = true;
        char lastState = '?';
        for (int i = 0; i < 50 && helperRunning; ++i) {
            lastState = processState(helperPid);
            helperRunning = processStillRunning(helperPid);
            if (helperRunning)
                ::usleep(10 * 1000);
        }
        if (helperRunning) {
            std::cerr << "helper pid=" << helperPid << " still running, state="
                      << (lastState ? lastState : '?') << " info=" << pidInfo
                      << "\n";
        }
        check(!helperRunning,
              "SIGTERM-ignoring helper was SIGKILL'd with the process group");
        std::filesystem::remove_all(tmp, ec);
    }

    // Relative PATH entries must be stored as absolute paths so spawn
    // still works after the service chdirs into a job workspace.
    {
        std::error_code ec;
        std::filesystem::path tmp =
            std::filesystem::temp_directory_path() /
            ("yt2mp3-path-" + std::to_string(::getpid()));
        std::filesystem::remove_all(tmp, ec);
        std::filesystem::create_directories(tmp / "tools");
        std::filesystem::create_directories(tmp / "other");
        std::filesystem::create_symlink("/bin/sh", tmp / "tools" / "yt-dlp");
        {
            CwdGuard cwd(tmp);
            EnvGuard path("PATH", "tools");
            yt2mp3::ToolPaths tools = yt2mp3::resolveToolPaths();
            check(!tools.downloader.empty(),
                  "relative PATH entry discovers the tool");
            check(std::filesystem::path(tools.downloader).is_absolute(),
                  "discovered tool path is stored as an absolute path");
            std::filesystem::current_path(tmp / "other");
            yt2mp3::ProcessRequest rel;
            rel.argv = {tools.downloader, "-c", "exit 0"};
            auto r = runner.run(rel);
            check(!r.spawnFailed && r.exitCode == 0,
                  "tool discovered via relative PATH still spawns after cwd "
                  "change");
        }
        std::filesystem::remove_all(tmp, ec);
    }

    std::cout << "process_runner: " << checks << " checks, " << failures
              << " failures\n";
    return failures == 0 ? 0 : 1;
}
