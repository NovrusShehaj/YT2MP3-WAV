#ifndef YT2MP3_CORE_H
#define YT2MP3_CORE_H

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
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
//
// A request has one of two sources: a YouTube URL (downloaded first) or,
// for repeatable offline runs, a local input file. Local paths exist only
// in the CLI request; the HTTP API never accepts them.
enum class SourceKind { kYouTube, kLocalFile };

struct ConversionRequest {
    SourceKind source = SourceKind::kYouTube;
    ParsedVideo video;  // kYouTube only
    std::filesystem::path
        localInput;  // kLocalFile only (absolute, regular file)
    OutputFormat format = OutputFormat::kMp3;
    // Opaque caller tag: the core never reads it. The API stores its job
    // id here so completion callbacks run on a worker thread can update
    // the right job record without a per-job thread.
    std::string clientTag;
};

ConversionRequest parseConversionRequest(const std::string& url,
                                         const std::string& format);

// Output profiles: one per format.
//   MP3: stereo 44.1 kHz at 192 kb/s, libmp3lame.
//   WAV: 16-bit PCM (pcm_s16le), stereo 44.1 kHz.
//   MP4: compatible H.264 video and AAC audio streams are stream-copied
//        (both tracks stay byte-for-byte unchanged). If the copy fails or
//        the result does not match the profile, the documented fallback
//        re-encodes video to H.264 (libx264, veryfast, CRF 23) and audio
//        to AAC 192 kb/s.
struct OutputProfile {
    OutputFormat format;
    const char* container;           // "mp3" | "wav" | "mp4"
    const char* audioCodec;          // required audio codec
    int sampleRate = 44100;          // 0 = preserve source
    int channels = 2;                // 0 = preserve source layout
    int audioBitrateKbps = 0;        // 0 for lossless PCM
    const char* videoCodec;          // nullptr for audio-only formats
    const char* fallbackVideoCodec;  // MP4 re-encode fallback (nullptr if none)
};
const OutputProfile& profileFor(OutputFormat format);

// ---------------------------------------------------------------------------
// Downloader adapter. The service talks to one small interface, so the
// concrete tool (yt-dlp or youtube-dl) is a startup choice, not a branch
// inside the job. Adapter flags are exercised against yt-dlp 2024.04.09
// and youtube-dl 2021.12.17; see tests/downloader_compat_smoke.sh.
// ---------------------------------------------------------------------------
class DownloaderAdapter {
public:
    virtual ~DownloaderAdapter() = default;
    virtual const char* name() const = 0;
    // Arguments for downloading canonicalUrl into outputTemplate
    // (a path containing %(ext)s). Audio-only formats ask for the audio
    // stream instead of a full video.
    virtual std::vector<std::string> buildArgs(
        const std::string& canonicalUrl,
        const std::filesystem::path& outputTemplate,
        OutputFormat format) const = 0;
    // Locate the file the downloader actually produced in the workspace.
    virtual std::filesystem::path locateOutput(
        const std::filesystem::path& workspace) const = 0;
};

std::unique_ptr<DownloaderAdapter> makeDownloaderAdapter(
    const std::string& downloaderPath);

// ---------------------------------------------------------------------------
// Process runner. Explicit argv, no shell. Implementations must report
// spawn failure separately from a nonzero exit, and must terminate and
// reap a child that misses its deadline.
// ---------------------------------------------------------------------------
struct ProcessRequest {
    std::vector<std::string> argv;  // argv[0] is the executable path
    bool stdinDevNull = true;
    std::int64_t timeoutMs = 120000;
    // Caps both the in-memory capture and on-disk copies of child
    // stdout/stderr. The runner drains pipes during execution so extra
    // output is discarded instead of growing unbounded temp files.
    std::size_t maxCapturedBytes = 65536;
    std::string workingDirectory;  // empty = inherit
    // Optional directory for a capped copy of the child's stdout/stderr
    // after the process exits (stdout.log / stderr.log). When set (the
    // service points it at the job workspace) those files are removed
    // with the workspace. When empty, nothing is written to disk.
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
    bool timedOut = false;  // deadline hit; child terminated and reaped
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

// Sum of regular-file sizes under dir. Files that disappear or fail to
// size between directory iteration and stat are skipped rather than
// counted as std::uintmax_t(-1).
std::uintmax_t directorySize(const std::filesystem::path& dir);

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
    // Optional: when a downloader path was resolved, the adapter built
    // from it is used for the job; the service creates one from
    // tools.downloader when this is null.
    std::shared_ptr<DownloaderAdapter> downloader;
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

    // Offline request: a local input file instead of a YouTube URL. The
    // file must exist and be a regular file; it is never downloaded.
    // CLI-only: the HTTP API never accepts local paths.
    static ConversionRequest makeLocalFileRequest(
        const std::filesystem::path& input, const std::string& format);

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

    // Invoked on a worker thread just before a job starts converting.
    // clientTag is the request's opaque tag. Must be quick and must not
    // call submit().
    using StartCallback = std::function<void(const ConversionRequest&)>;
    void setStartCallback(StartCallback callback);

    // Completion callback invoked on the worker thread that ran the job,
    // right after it finishes. No extra thread is created; the callback
    // runs inside the bounded pool, so it must be quick and must not call
    // submit() (it would block a worker). errorKind is ErrorKind cast to
    // int, meaningful only when ok is false; clientTag is the request's
    // opaque tag.
    using CompletionCallback =
        std::function<void(const ConversionRequest&, bool ok, const JobResult&,
                           int errorKind, const std::string& message)>;
    void setCompletionCallback(CompletionCallback callback);

    // Stops accepting jobs, fails queued jobs and joins all workers.
    // Idempotent. The destructor calls it; it is also public so callers
    // can drain workers before destroying state their callbacks use.
    void shutdown();

    std::size_t activeCount() const;
    // Pending jobs without a reserved worker.
    std::size_t queuedCount() const;

private:
    struct Pending {
        ConversionRequest request;
        std::promise<JobResult> promise;
    };
    void workerLoop();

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
    StartCallback startCallback_;
    CompletionCallback completionCallback_;
};

}  // namespace yt2mp3

#endif  // YT2MP3_CORE_H
