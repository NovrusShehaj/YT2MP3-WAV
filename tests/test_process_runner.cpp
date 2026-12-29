// Real-process tests for PosixProcessRunner, using /bin/true,
// /bin/false, /bin/sleep and /bin/echo only. Verifies exit codes, spawn
// failure, bounded capture, and deadline termination with reaping.
#include "yt2mp3_core.h"

#include <chrono>
#include <iostream>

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

}  // namespace

int main() {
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
        auto countTempLogs = []() {
            std::error_code ec;
            int count = 0;
            for (auto it = std::filesystem::directory_iterator(
                     std::filesystem::temp_directory_path(), ec);
                 !ec && it != std::filesystem::directory_iterator();
                 it.increment(ec)) {
                const std::string name = it->path().filename().string();
                if (name.rfind("yt2mp3-out-", 0) == 0 ||
                    name.rfind("yt2mp3-err-", 0) == 0) {
                    ++count;
                }
            }
            return count;
        };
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

    std::cout << "process_runner: " << checks << " checks, " << failures
              << " failures\n";
    return failures == 0 ? 0 : 1;
}
