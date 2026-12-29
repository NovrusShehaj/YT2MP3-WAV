#ifndef YT2MP3_CORE_H
#define YT2MP3_CORE_H

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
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
    kBusy,           // the bounded job queue is full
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

// A fully validated request: URL parsed to an ID and format parsed to an
// enum exactly once, at the interface boundary. The service never
// re-parses a string.
struct ConversionRequest {
    ParsedVideo video;
    OutputFormat format;
};

ConversionRequest parseConversionRequest(const std::string& url,
                                         const std::string& format);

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
    // Where the runner writes the child's stdout/stderr. When set, the
    // diagnostic files live inside the job workspace, so they are covered
    // by the workspace size cap and removed with the workspace. When
    // empty, the runner uses its own private temp files and deletes them
    // before returning (including on spawn failure).
    std::filesystem::path diagnosticsDirectory;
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
    std::string ffprobe;  // required: stream verification before publish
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
//   - ffprobe is required: a missing ffprobe, a probe failure, or a
//     stream mismatch fails the job and never publishes.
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

    // The boundary entry point: validates the URL and format once and
    // returns a request the service accepts without re-parsing. Invalid
    // input throws Error(kInvalidInput) here, before any service exists
    // or process starts.
    static ConversionRequest makeRequest(const std::string& url,
                                         const std::string& format);

    // Run an already-validated request. Never re-parses strings.
    JobResult convert(const ConversionRequest& request);

    // Convenience for callers that hold raw strings: validates once and
    // delegates to the request overload.
    JobResult convert(const std::string& url, const std::string& format);

    // Convenience for callers that already parsed the URL.
    JobResult convert(const ParsedVideo& video, OutputFormat format);

private:
    ProcessRunner& runner_;
    JobConfig config_;
};

// ---------------------------------------------------------------------------
// Bounded worker queue. Conversions run on a fixed pool of worker threads;
// at most maxConcurrent jobs run at once and up to maxQueue more wait.
// A submitted job reserves an available worker or takes a waiting slot.
// submit() throws Error(kBusy) when both types of slot are occupied.
// ---------------------------------------------------------------------------
class JobQueue {
public:
    explicit JobQueue(ConversionService& service, std::size_t maxConcurrent = 2,
                      std::size_t maxQueue = 8);
    ~JobQueue();

    JobQueue(const JobQueue&) = delete;
    JobQueue& operator=(const JobQueue&) = delete;

    // Runs the job asynchronously. Throws Error(kBusy) when saturated.
    std::shared_future<JobResult> submit(const ConversionRequest& request);

    std::size_t activeCount() const;
    // Pending jobs without a reserved worker.
    std::size_t queuedCount() const;

private:
    struct Pending {
        ConversionRequest request;
        std::promise<JobResult> promise;
    };
    void workerLoop();
    void shutdown();

    ConversionService& service_;
    std::size_t maxConcurrent_;
    std::size_t maxQueue_;
    mutable std::mutex mutex_;
    std::condition_variable workCv_;
    std::condition_variable idleCv_;
    std::deque<std::shared_ptr<Pending>> queue_;
    std::vector<std::thread> workers_;
    std::size_t active_ = 0;
    bool stopping_ = false;
};

}  // namespace yt2mp3

#endif  // YT2MP3_CORE_H
