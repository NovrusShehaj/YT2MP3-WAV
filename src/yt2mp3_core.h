#ifndef YT2MP3_CORE_H
#define YT2MP3_CORE_H

#include <cstdint>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace yt2mp3 {

// ---------------------------------------------------------------------------
// Error taxonomy. Interfaces map these onto exit codes / HTTP statuses; the
// core never prints and never touches the shell.
// ---------------------------------------------------------------------------
enum class ErrorKind {
    kInvalidInput,   // bad URL or format: caller should fix the request
    kToolMissing,    // a required external tool was not found at startup
    kSpawnFailed,    // process could not be started at all
    kToolFailed,     // child ran but exited nonzero
    kToolTimedOut,   // deadline hit; child was terminated and reaped
    kOutputExists,   // destination already exists; nothing was written
    kPublishFailed,  // staged output could not be published
    kInternal        // unexpected internal failure
};

class Error : public std::exception {
public:
    Error(ErrorKind kind, std::string message)
        : kind_(kind), message_(std::move(message)) {}
    ErrorKind kind() const noexcept { return kind_; }
    const char* what() const noexcept override { return message_.c_str(); }
    const std::string& message() const noexcept { return message_; }

private:
    ErrorKind kind_;
    std::string message_;
};

// ---------------------------------------------------------------------------
// Formats. Parsed once, at the boundary, into this enum. A string format
// never reaches the process layer.
// ---------------------------------------------------------------------------
enum class OutputFormat { kMp3, kMp4, kWav };

OutputFormat parseFormat(const std::string& format);
const char* formatExtension(OutputFormat format);  // "mp3" | "mp4" | "wav"
const char* formatMimeType(OutputFormat format);

// ---------------------------------------------------------------------------
// URL parsing. One entry point. Accepts exactly:
//   https://youtube.com/watch?v=<ID>[/...]
//   https://www.youtube.com/watch?v=<ID>[/...]
//   https://youtu.be/<ID>
// where <ID> is exactly 11 characters from [A-Za-z0-9_-]. Returns the
// validated ID and rebuilds a canonical https://www.youtube.com/watch?v=<ID>
// URL. Everything else (credentials, ports, other schemes/hosts, duplicate
// v, malformed escapes, unexpected paths, extra path segments) is rejected
// before any process starts.
// ---------------------------------------------------------------------------
struct ParsedVideo {
    std::string videoId;
    std::string canonicalUrl;
};

ParsedVideo parseYouTubeUrl(const std::string& url);

// ---------------------------------------------------------------------------
// Process runner. Explicit argv, no shell. Implementations must report
// spawn failure separately from a nonzero exit, and must terminate and
// reap a child that misses its deadline.
// ---------------------------------------------------------------------------
struct ProcessRequest {
    std::vector<std::string> argv;  // argv[0] is the executable path
    bool stdinDevNull = true;
    std::int64_t timeoutMs = 120000;
    std::size_t maxCapturedBytes = 65536;
    std::string workingDirectory;  // empty = inherit
    // Invoked from the runner's wait loop while the child is alive. The
    // service uses it to abort a job whose workspace is growing past the
    // configured size cap *while* the child is still running. Return false
    // to stop the child; it is terminated and reaped and the result has
    // aborted == true (and timedOut == false).
    std::function<bool()> onProgress;
};

struct ProcessResult {
    int exitCode = -1;
    std::string stdoutCaptured;
    std::string stderrCaptured;
    bool timedOut = false;   // deadline hit; child terminated and reaped
    bool aborted = false;   // onProgress returned false; child terminated
    bool spawnFailed = false;
};

class ProcessRunner {
public:
    virtual ~ProcessRunner() = default;
    virtual ProcessResult run(const ProcessRequest& request) = 0;
};

// Real runner: posix_spawn on Linux/macOS. The production path.
class PosixProcessRunner : public ProcessRunner {
public:
    ProcessResult run(const ProcessRequest& request) override;
};

// ---------------------------------------------------------------------------
// Tool paths, resolved once at startup. A missing tool is reported up front
// (kToolMissing), never as a shell "command not found".
// ---------------------------------------------------------------------------
struct ToolPaths {
    std::string downloader;  // yt-dlp (preferred) or youtube-dl
    std::string ffmpeg;
    std::string ffprobe;  // optional, used for stream verification when present
};

ToolPaths resolveToolPaths();

// ---------------------------------------------------------------------------
// Conversion service. Owns the whole job lifecycle:
//   validate -> private unique workspace *inside the destination
//   directory* (so publish is a same-filesystem rename/link) ->
//   download -> convert -> verify streams -> no-clobber publish.
// Throws yt2mp3::Error on failure; the workspace is removed on every exit
// path, after any child process has been stopped.
//
// Resource bounds:
//   - download and convert deadlines (child is terminated and reaped);
//   - a workspace size cap checked *while* each child runs, via the
//     runner's onProgress hook: exceeding it terminates the child instead
//     of only discovering the overshoot after the download finished;
//   - ffprobe, when present, is mandatory verification: a probe failure
//     fails the job, never publishes.
// ---------------------------------------------------------------------------
struct JobConfig {
    ToolPaths tools;
    std::filesystem::path outputDirectory;  // destination root
    std::int64_t downloadTimeoutMs = 300000;
    std::int64_t convertTimeoutMs = 180000;
    std::uintmax_t maxWorkspaceBytes = 1024ull * 1024ull * 1024ull;  // 1 GiB
};

struct JobResult {
    std::string videoId;
    OutputFormat format;
    std::filesystem::path outputPath;  // actual published path
    std::string mimeType;
    std::uintmax_t bytesWritten = 0;
};

class ConversionService {
public:
    ConversionService(ProcessRunner& runner, JobConfig config);

    // Validate first, then run the job. Invalid input starts zero processes.
    JobResult convert(const std::string& url, const std::string& format);

    // Same, but with an already-parsed format.
    JobResult convert(const std::string& url, OutputFormat format);

private:
    ProcessRunner& runner_;
    JobConfig config_;
};

}  // namespace yt2mp3

#endif  // YT2MP3_CORE_H
