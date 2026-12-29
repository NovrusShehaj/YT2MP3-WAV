#include "yt2mp3_core.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace yt2mp3 {
namespace {

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

bool isVideoIdChar(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool isValidVideoId(const std::string& id) {
    if (id.size() != 11) return false;
    return std::all_of(id.begin(), id.end(), isVideoIdChar);
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                  [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool isHexDigit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

// Every '%' must be followed by exactly two hex digits. Other bytes are
// left alone; callers validate the fields they actually use.
bool hasValidEscapes(const std::string& s) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%') {
            if (i + 2 >= s.size() || !isHexDigit(s[i + 1]) ||
                !isHexDigit(s[i + 2])) {
                return false;
            }
            i += 2;
        }
    }
    return true;
}

// Split a query string on '&'. Each entry is {name, value, hasEquals}.
// A bare "foo" entry has hasEquals == false and an empty value.
struct QueryParam {
    std::string name;
    std::string value;
    bool hasEquals;
};

std::vector<QueryParam> splitQuery(const std::string& query) {
    std::vector<QueryParam> out;
    std::size_t start = 0;
    while (start <= query.size()) {
        std::size_t amp = query.find('&', start);
        std::string piece =
            query.substr(start, amp == std::string::npos
                                    ? std::string::npos
                                    : amp - start);
        if (!piece.empty()) {
            std::size_t eq = piece.find('=');
            if (eq == std::string::npos) {
                out.push_back({piece, "", false});
            } else {
                out.push_back({piece.substr(0, eq), piece.substr(eq + 1), true});
            }
        }
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
    return out;
}

[[noreturn]] void invalidUrl(const std::string& why) {
    throw Error(ErrorKind::kInvalidInput, "invalid YouTube URL: " + why);
}

}  // namespace

// ---------------------------------------------------------------------------
// Formats
// ---------------------------------------------------------------------------

OutputFormat parseFormat(const std::string& format) {
    if (format == "mp3") return OutputFormat::kMp3;
    if (format == "mp4") return OutputFormat::kMp4;
    if (format == "wav") return OutputFormat::kWav;
    throw Error(ErrorKind::kInvalidInput, "unsupported format: '" + format +
                                              "' (expected mp3, mp4, or wav)");
}

const char* formatExtension(OutputFormat format) {
    switch (format) {
        case OutputFormat::kMp3: return "mp3";
        case OutputFormat::kMp4: return "mp4";
        case OutputFormat::kWav: return "wav";
    }
    return "";
}

const char* formatMimeType(OutputFormat format) {
    switch (format) {
        case OutputFormat::kMp3: return "audio/mpeg";
        case OutputFormat::kMp4: return "video/mp4";
        case OutputFormat::kWav: return "audio/wav";
    }
    return "application/octet-stream";
}

// ---------------------------------------------------------------------------
// URL parsing
// ---------------------------------------------------------------------------

ParsedVideo parseYouTubeUrl(const std::string& url) {
    if (url.empty()) invalidUrl("empty");
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f || c == '\\') {
            invalidUrl("contains whitespace, control character, or backslash");
        }
    }

    std::size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) invalidUrl("missing scheme");
    if (url.substr(0, schemeEnd) != "https") {
        invalidUrl("only https URLs are accepted");
    }

    std::string rest = url.substr(schemeEnd + 3);
    // Discard any fragment: it never identifies a video.
    std::size_t hash = rest.find('#');
    if (hash != std::string::npos) rest.erase(hash);

    // Authority ends at the first '/', '?' or end of string.
    std::size_t authEnd = rest.find_first_of("/?");
    std::string authority =
        authEnd == std::string::npos ? rest : rest.substr(0, authEnd);
    if (authority.empty()) invalidUrl("missing host");
    if (authority.find('@') != std::string::npos) {
        invalidUrl("credentials in URL are not allowed");
    }
    if (authority.find(':') != std::string::npos) {
        invalidUrl("ports are not allowed");
    }
    std::string host = toLower(authority);
    const bool isWatchHost = host == "youtube.com" || host == "www.youtube.com";
    const bool isShortHost = host == "youtu.be";
    if (!isWatchHost && !isShortHost) invalidUrl("unrecognized host '" + host + "'");

    std::string pathAndQuery =
        authEnd == std::string::npos ? std::string() : rest.substr(authEnd);
    std::size_t qmark = pathAndQuery.find('?');
    std::string path = qmark == std::string::npos
                           ? pathAndQuery
                           : pathAndQuery.substr(0, qmark);
    bool hasQuery = qmark != std::string::npos;
    std::string query =
        hasQuery ? pathAndQuery.substr(qmark + 1) : std::string();
    if (hasQuery && !hasValidEscapes(query)) {
        invalidUrl("malformed percent-encoding in query");
    }

    std::string videoId;
    if (isShortHost) {
        // Exactly one path segment: /<ID>
        if (path.size() != 12 || path[0] != '/') {
            invalidUrl("youtu.be links must have exactly one path segment");
        }
        videoId = path.substr(1);
        if (!isValidVideoId(videoId)) {
            invalidUrl("youtu.be ID must be exactly 11 characters of "
                       "[A-Za-z0-9_-]");
        }
        // The ID comes from the path only; a v= parameter would be a
        // second, conflicting source of identity.
        for (const auto& param : splitQuery(query)) {
            if (param.name == "v") {
                invalidUrl("youtu.be link must not carry a v parameter");
            }
        }
    } else {
        if (path != "/watch") invalidUrl("only /watch paths are accepted");
        if (!hasQuery) invalidUrl("/watch link is missing a v parameter");
        int vCount = 0;
        std::string vValue;
        for (const auto& param : splitQuery(query)) {
            if (param.name == "v") {
                ++vCount;
                vValue = param.value;
            }
        }
        if (vCount != 1) invalidUrl("exactly one v parameter is required");
        if (vValue.find('%') != std::string::npos) {
            invalidUrl("v parameter must be an unencoded 11-character ID");
        }
        if (!isValidVideoId(vValue)) {
            invalidUrl("v parameter must be exactly 11 characters of "
                       "[A-Za-z0-9_-]");
        }
        videoId = vValue;
    }

    return {videoId, "https://www.youtube.com/watch?v=" + videoId};
}

// ---------------------------------------------------------------------------
// Tool resolution (PATH search, at startup)
// ---------------------------------------------------------------------------

std::filesystem::path findOnPath(const std::string& name) {
    const char* pathEnv = std::getenv("PATH");
    if (pathEnv == nullptr || *pathEnv == '\0') return {};
    std::string pathEnvStr(pathEnv);
    std::size_t start = 0;
    while (start <= pathEnvStr.size()) {
        std::size_t colon = pathEnvStr.find(':', start);
        std::string dir = pathEnvStr.substr(
            start, colon == std::string::npos ? std::string::npos : colon - start);
        if (!dir.empty()) {
            std::filesystem::path candidate =
                std::filesystem::path(dir) / name;
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec)) {
#if defined(__unix__) || defined(__APPLE__)
                if (::access(candidate.c_str(), X_OK) == 0) return candidate;
#else
                return candidate;
#endif
            }
        }
        if (colon == std::string::npos) break;
        start = colon + 1;
    }
    return {};
}

ToolPaths resolveToolPaths() {
    ToolPaths tools;
    auto downloader = findOnPath("yt-dlp");
    if (downloader.empty()) downloader = findOnPath("youtube-dl");
    if (!downloader.empty()) tools.downloader = downloader.string();
    auto ffmpeg = findOnPath("ffmpeg");
    if (!ffmpeg.empty()) tools.ffmpeg = ffmpeg.string();
    auto ffprobe = findOnPath("ffprobe");
    if (!ffprobe.empty()) tools.ffprobe = ffprobe.string();
    return tools;
}

// ---------------------------------------------------------------------------
// Per-job workspace: a private unique directory *inside the destination
// directory*, so the staged output and the final destination are always
// on the same filesystem. Publishing is then a rename/link, never a
// cross-device copy. RAII cleanup runs on every exit path; the
// destructor only removes the directory, child processes must already
// be stopped by the caller.
// ---------------------------------------------------------------------------
namespace {

std::string randomSuffix() {
    static std::atomic<unsigned long long> counter{0};
    std::random_device rd;
    unsigned long long seed =
        (static_cast<unsigned long long>(rd()) << 32) ^ rd();
    unsigned long long tick = static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    unsigned long long n = seed ^ tick ^
        (++counter * 0x9E3779B97F4A7C15ULL);
    const char* hex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 16; ++i) out += hex[(n >> (i * 4)) & 0xf];
    return out;
}

class JobWorkspace {
public:
    explicit JobWorkspace(std::filesystem::path destinationRoot) {
        if (destinationRoot.empty()) {
            throw Error(ErrorKind::kInternal, "destination directory is not set");
        }
        for (int attempt = 0; attempt < 100; ++attempt) {
            path_ = destinationRoot / (".yt2mp3-job-" + randomSuffix());
            std::error_code createEc;
            if (std::filesystem::create_directory(path_, createEc)) {
                created_ = true;
                break;
            }
            if (attempt == 99) {
                throw Error(ErrorKind::kInternal, "could not create a unique job workspace");
            }
        }
        chmodPrivate();
    }

    JobWorkspace(const JobWorkspace&) = delete;
    JobWorkspace& operator=(const JobWorkspace&) = delete;

    ~JobWorkspace() {
        if (!created_) return;
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& path() const { return path_; }

private:
    void chmodPrivate() {
#if defined(__unix__) || defined(__APPLE__)
        ::chmod(path_.c_str(), 0700);
#endif
    }
    std::filesystem::path path_;
    bool created_ = false;
};

std::uintmax_t directorySize(const std::filesystem::path& dir) {
    std::error_code ec;
    std::uintmax_t total = 0;
    for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        std::error_code fileEc;
        if (it->is_regular_file(fileEc) && !fileEc) {
            total += std::filesystem::file_size(it->path(), fileEc);
        }
    }
    return total;
}

std::string firstDiagnostic(const std::string& text, std::size_t limit) {
    std::string tail = text.substr(text.size() > limit ? text.size() - limit : 0);
    // Keep the last line: exit diagnostics are usually at the end.
    std::size_t newline = tail.rfind('\n');
    if (newline != std::string::npos) {
        std::string last = tail.substr(newline + 1);
        if (!last.empty()) return last;
    }
    return tail.empty() ? std::string("(no diagnostics)") : tail;
}

Error fromProcessResult(const ProcessResult& result, const char* stage,
                        const std::string& tool) {
    if (result.spawnFailed) {
        return Error(ErrorKind::kSpawnFailed,
                     std::string(stage) + ": failed to start " + tool);
    }
    if (result.timedOut) {
        return Error(ErrorKind::kToolTimedOut,
                     std::string(stage) + ": " + tool + " timed out and was terminated");
    }
    return Error(ErrorKind::kToolFailed,
                 std::string(stage) + ": " + tool + " exited with code " +
                     std::to_string(result.exitCode) + ": " +
                     firstDiagnostic(result.stderrCaptured, 4096));
}

// ---------------------------------------------------------------------------
// FFmpeg argument builders. Stdin is disabled (-nostdin) everywhere; the
// overwrite policy is explicit. All paths are passed as single argv items.
// ---------------------------------------------------------------------------
// The output template's extension must match what the downloader
// actually writes. For audio-only jobs, yt-dlp's --extract-audio
// --audio-format wav replaces the -o extension with .wav, so asking for
// "input.mp4" produces "input.wav" and a later check for input.mp4 fails.
// Video jobs use -f .../mp4, which produces the requested .mp4.
std::filesystem::path downloadInputPath(const std::filesystem::path& workspace,
                                        bool audioOnly) {
    return workspace / (audioOnly ? "input.wav" : "input.mp4");
}

std::vector<std::string> downloadArgv(const std::string& downloader,
                                      const std::string& canonicalUrl,
                                      const std::filesystem::path& inputPath,
                                      bool audioOnly) {
    std::vector<std::string> argv = {downloader,
                                     "--no-playlist",
                                     "--no-progress",
                                     "--no-warnings",
                                     "--retries", "3",
                                     "--no-color"};
    if (audioOnly) {
        argv.push_back("--extract-audio");
        argv.push_back("--audio-format");
        argv.push_back("wav");
    } else {
        argv.push_back("-f");
        argv.push_back("bestvideo[ext=mp4]+bestaudio[ext=m4a]/mp4");
    }
    argv.push_back("-o");
    argv.push_back(inputPath.string());
    argv.push_back(canonicalUrl);
    return argv;
}

std::vector<std::string> convertArgv(const std::string& ffmpeg,
                                     OutputFormat format,
                                     const std::filesystem::path& inputPath,
                                     const std::filesystem::path& stagedPath) {
    std::vector<std::string> argv = {ffmpeg,
                                     "-nostdin",
                                     "-y",
                                     "-i", inputPath.string()};
    switch (format) {
        case OutputFormat::kMp3:
            argv.insert(argv.end(),
                        {"-vn", "-ar", "44100", "-ac", "2",
                         "-b:a", "192k", "-codec:a", "libmp3lame"});
            break;
        case OutputFormat::kWav:
            argv.insert(argv.end(),
                        {"-vn", "-ar", "44100", "-ac", "2",
                         "-codec:a", "pcm_s16le"});
            break;
        case OutputFormat::kMp4:
            // Video re-encoded only if needed; audio is stream-copied. The
            // previous behaviour (no codecs at all) was kept deliberately:
            // it copies streams when possible. Stream verification below
            // rejects an MP4 with no video or no audio track.
            argv.insert(argv.end(), {"-c:v", "copy", "-c:a", "aac"});
            break;
    }
    argv.push_back(stagedPath.string());
    return argv;
}

std::vector<std::string> probeArgv(const std::string& ffprobe,
                                   const std::filesystem::path& file) {
    return {ffprobe, "-v", "error", "-show_entries", "stream=codec_type",
            "-of", "csv=p=0", file.string()};
}

bool hasRequiredStreams(const std::string& probeOutput, OutputFormat format) {
    bool hasAudio = false, hasVideo = false;
    std::size_t start = 0;
    while (start <= probeOutput.size()) {
        std::size_t nl = probeOutput.find('\n', start);
        std::string line = probeOutput.substr(
            start, nl == std::string::npos ? std::string::npos : nl - start);
        if (line == "audio") hasAudio = true;
        if (line == "video") hasVideo = true;
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    switch (format) {
        case OutputFormat::kMp3:
        case OutputFormat::kWav: return hasAudio && !hasVideo;
        case OutputFormat::kMp4: return hasAudio && hasVideo;
    }
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// ConversionService
// ---------------------------------------------------------------------------

ConversionService::ConversionService(ProcessRunner& runner, JobConfig config)
    : runner_(runner), config_(std::move(config)) {
    if (config_.tools.downloader.empty()) {
        throw Error(ErrorKind::kToolMissing,
                    "no downloader found on PATH (looked for yt-dlp, then youtube-dl)");
    }
    if (config_.tools.ffmpeg.empty()) {
        throw Error(ErrorKind::kToolMissing, "ffmpeg not found on PATH");
    }
    // Stream verification is mandatory, so ffprobe is required too.
    if (config_.tools.ffprobe.empty()) {
        throw Error(ErrorKind::kToolMissing,
                    "ffprobe not found on PATH (required for stream verification)");
    }
    if (config_.outputDirectory.empty()) {
        throw Error(ErrorKind::kInvalidInput, "output directory is not set");
    }
    std::error_code ec;
    std::filesystem::create_directories(config_.outputDirectory, ec);
    if (ec || !std::filesystem::is_directory(config_.outputDirectory)) {
        throw Error(ErrorKind::kInternal,
                    "cannot create output directory: " +
                        config_.outputDirectory.string());
    }
    // Canonicalize to an absolute path. Child processes chdir into the
    // job workspace, so relative argv paths (e.g. "out/.yt2mp3-job-..")
    // would resolve against the wrong base directory.
    std::error_code canonEc;
    std::filesystem::path absolute =
        std::filesystem::canonical(config_.outputDirectory, canonEc);
    if (!canonEc) config_.outputDirectory = absolute;
}

ConversionRequest ConversionService::makeRequest(const std::string& url,
                                                 const std::string& format) {
    return {parseYouTubeUrl(url), parseFormat(format)};
}

JobResult ConversionService::convert(const std::string& url,
                                     const std::string& format) {
    return convert(makeRequest(url, format));
}

JobResult ConversionService::convert(const ParsedVideo& video,
                                     OutputFormat format) {
    return convert(ConversionRequest{video, format});
}

JobResult ConversionService::convert(const ConversionRequest& request) {
    // No string parsing here: the request was validated once at the
    // boundary and carries the parsed ID and format enum.
    const ParsedVideo& parsed = request.video;
    const OutputFormat format = request.format;

    // The workspace lives inside the destination directory so publish is
    // always a same-filesystem operation.
    JobWorkspace workspace(config_.outputDirectory);
    const bool audioOnly = format != OutputFormat::kMp4;
    const std::filesystem::path inputPath =
        downloadInputPath(workspace.path(), audioOnly);
    const std::filesystem::path stagedPath =
        workspace.path() / ("output." + std::string(formatExtension(format)));
    // Child diagnostics live inside the workspace, so the size cap covers
    // them and workspace cleanup removes them.
    const std::filesystem::path diagnosticsDir = workspace.path() / "diag";
    std::error_code diagEc;
    std::filesystem::create_directory(diagnosticsDir, diagEc);

    // Enforce the size cap while the child is running, not after it
    // finishes. Returning false from onProgress terminates the child.
    auto workspaceWithinCap = [this, &workspace]() {
        return directorySize(workspace.path()) <= config_.maxWorkspaceBytes;
    };
    auto capExceeded = [this]() {
        return Error(ErrorKind::kToolFailed,
                     "job exceeded the configured workspace size limit of " +
                         std::to_string(config_.maxWorkspaceBytes) + " bytes");
    };

    ProcessRequest downloadReq;
    downloadReq.argv = downloadArgv(config_.tools.downloader, parsed.canonicalUrl,
                                   inputPath, audioOnly);
    downloadReq.timeoutMs = config_.downloadTimeoutMs;
    downloadReq.workingDirectory = workspace.path().string();
    downloadReq.diagnosticsDirectory = diagnosticsDir;
    downloadReq.onProgress = workspaceWithinCap;
    ProcessResult download = runner_.run(downloadReq);
    if (download.aborted) {
        throw capExceeded();
    }
    if (download.spawnFailed || download.timedOut || download.exitCode != 0) {
        throw fromProcessResult(download, "download", config_.tools.downloader);
    }
    if (!std::filesystem::is_regular_file(inputPath)) {
        throw Error(ErrorKind::kToolFailed,
                    "download finished but produced no input file");
    }
    if (!workspaceWithinCap()) {
        throw capExceeded();
    }

    ProcessRequest convertReq;
    convertReq.argv = convertArgv(config_.tools.ffmpeg, format, inputPath,
                                  stagedPath);
    convertReq.timeoutMs = config_.convertTimeoutMs;
    convertReq.workingDirectory = workspace.path().string();
    convertReq.diagnosticsDirectory = diagnosticsDir;
    convertReq.onProgress = workspaceWithinCap;
    ProcessResult conversion = runner_.run(convertReq);
    if (conversion.aborted) {
        throw capExceeded();
    }
    if (conversion.spawnFailed || conversion.timedOut ||
        conversion.exitCode != 0) {
        throw fromProcessResult(conversion, "convert", config_.tools.ffmpeg);
    }
    if (!std::filesystem::is_regular_file(stagedPath)) {
        throw Error(ErrorKind::kToolFailed,
                    "conversion finished but produced no output file");
    }
    if (!workspaceWithinCap()) {
        throw capExceeded();
    }

    // Verify the staged file before it can be published. Verification is
    // mandatory: the constructor already rejected a missing ffprobe, and
    // a probe error or a stream mismatch is fatal. Nothing publishes
    // without a successful stream check.
    if (config_.tools.ffprobe.empty()) {
        throw Error(ErrorKind::kToolMissing,
                    "ffprobe not found on PATH (required for stream verification)");
    }
    {
        ProcessRequest probeReq;
        probeReq.argv = probeArgv(config_.tools.ffprobe, stagedPath);
        probeReq.timeoutMs = 30000;
        probeReq.workingDirectory = workspace.path().string();
        probeReq.diagnosticsDirectory = diagnosticsDir;
        probeReq.onProgress = workspaceWithinCap;
        ProcessResult probe = runner_.run(probeReq);
        if (probe.aborted || !workspaceWithinCap()) {
            throw capExceeded();
        }
        if (probe.spawnFailed || probe.timedOut || probe.exitCode != 0) {
            throw fromProcessResult(probe, "probe", config_.tools.ffprobe);
        }
        if (!hasRequiredStreams(probe.stdoutCaptured, format)) {
            throw Error(ErrorKind::kToolFailed,
                        "converted file does not have the required streams for " +
                            std::string(formatExtension(format)));
        }
    }

    // Publish atomically with link(2): the hard link fails with EEXIST if
    // the destination exists, so an existing file is never touched and
    // two racing jobs cannot clobber each other. The link points at the
    // staged inode, so the destination is complete the moment it appears;
    // the workspace copy is removed by the JobWorkspace destructor.
    const std::filesystem::path destination =
        config_.outputDirectory /
        ("output_" + parsed.videoId + "." +
         std::string(formatExtension(format)));
#if defined(__unix__) || defined(__APPLE__)
    if (::link(stagedPath.c_str(), destination.c_str()) != 0) {
        if (errno == EEXIST) {
            throw Error(ErrorKind::kOutputExists,
                        "destination already exists: " + destination.string());
        }
        throw Error(ErrorKind::kPublishFailed,
                    "could not publish output to " + destination.string() +
                        ": " + std::strerror(errno));
    }
#else
    std::error_code renameEc;
    std::filesystem::rename(stagedPath, destination, renameEc);
    if (renameEc) {
        throw Error(ErrorKind::kPublishFailed,
                    "could not publish output to " + destination.string() +
                        ": " + renameEc.message());
    }
#endif

    JobResult result;
    result.videoId = parsed.videoId;
    result.format = format;
    result.outputPath = destination;
    result.mimeType = formatMimeType(format);
    std::error_code sizeEc;
    result.bytesWritten = std::filesystem::file_size(destination, sizeEc);
    if (sizeEc) result.bytesWritten = 0;
    return result;
}

// ---------------------------------------------------------------------------
// JobQueue
// ---------------------------------------------------------------------------

JobQueue::JobQueue(ConversionService& service, std::size_t maxConcurrent,
                   std::size_t maxQueue)
    : service_(service),
      maxConcurrent_(maxConcurrent == 0 ? 1 : maxConcurrent),
      maxQueue_(maxQueue) {
    for (std::size_t i = 0; i < maxConcurrent_; ++i) {
        workers_.emplace_back([this] { workerLoop(); });
    }
}

JobQueue::~JobQueue() { shutdown(); }

void JobQueue::shutdown() {
    std::deque<std::shared_ptr<Pending>> abandoned;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return;
        stopping_ = true;
        abandoned.swap(queue_);
    }
    workCv_.notify_all();
    // Queued jobs that never started get an explicit error instead of a
    // broken promise (which would surface as future_error at the caller).
    for (auto& pending : abandoned) {
        try {
            throw Error(ErrorKind::kBusy, "conversion queue is shutting down");
        } catch (...) {
            pending->promise.set_exception(std::current_exception());
        }
    }
    for (auto& worker : workers_) {
        if (worker.joinable()) worker.join();
    }
    workers_.clear();
}

std::size_t JobQueue::activeCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
}

std::size_t JobQueue::queuedCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t availableWorkers = maxConcurrent_ - active_;
    return queue_.size() - std::min(queue_.size(), availableWorkers);
}

std::shared_future<JobResult> JobQueue::submit(const ConversionRequest& request) {
    auto pending = std::make_shared<Pending>();
    pending->request = request;
    std::shared_future<JobResult> future = pending->promise.get_future().share();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Pending jobs reserve available workers immediately. Only jobs
        // beyond those reservations use a waiting slot.
        const std::size_t availableWorkers = maxConcurrent_ - active_;
        const std::size_t pendingJobs = queue_.size();
        if (stopping_ ||
            (pendingJobs >= availableWorkers &&
             pendingJobs - availableWorkers >= maxQueue_)) {
            throw Error(ErrorKind::kBusy,
                        "conversion queue is full; try again later");
        }
        queue_.push_back(pending);
    }
    workCv_.notify_one();
    return future;
}

void JobQueue::workerLoop() {
    for (;;) {
        std::shared_ptr<Pending> pending;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            workCv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) return;
            pending = queue_.front();
            queue_.pop_front();
            ++active_;
        }
        try {
            pending->promise.set_value(service_.convert(pending->request));
        } catch (const std::exception& e) {
            pending->promise.set_exception(std::current_exception());
        } catch (...) {
            pending->promise.set_exception(std::current_exception());
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            --active_;
        }
        idleCv_.notify_all();
    }
}

}  // namespace yt2mp3
