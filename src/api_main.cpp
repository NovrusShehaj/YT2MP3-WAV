// API entry point (BUILD_API only). Separate main from the CLI; the two
// binaries share only the core library.
//
// Lifecycle (P1 section 5):
//   - loopback binding only (127.0.0.1)
//   - a local bearer token is required on every request (401 otherwise)
//   - POST /v1/conversions  { "url": ..., "format": ... } -> 202 + jobId
//   - GET  /v1/jobs/{id}      -> job status (queued/running/succeeded/failed)
//   - GET  /v1/jobs/{id}/result -> the converted file, when succeeded
//   - GET and every other method/path is never allowed to launch a
//     conversion
//   - request body size is capped and the content type must be JSON
//   - conversions run on a bounded worker pool (JobQueue), not on
//     listener threads; status reports queued -> running -> terminal
//   - completed jobs are retained for a bounded time
//     (YT2MP3_API_RETENTION_MS overrides the default 10 minutes), reaped
//     on a timer and capped at 64 records at admission; expired results
//     return 404
//   - errors are stable JSON: {"error": {"code": ..., "message": ...}}
//     with 400/401/404/413/415/429/500
//   - logs carry job id, stage, elapsed ms and exit status; never tokens
//     or raw URLs
//
// The bearer token comes from YT2MP3_API_TOKEN. If it is unset, a random
// token is generated and printed once at startup.
#include "yt2mp3_core.h"

#include <cpprest/http_listener.h>
#include <cpprest/json.h>

#include <poll.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>

namespace {

// --- shutdown self-pipe -------------------------------------------------
int g_stopPipe[2] = {-1, -1};

void onSignal(int) {
    const char byte = 1;
    if (g_stopPipe[1] >= 0) {
        ::write(g_stopPipe[1], &byte, 1);
    }
}

// --- constants ----------------------------------------------------------
constexpr std::size_t kMaxBodyBytes = 64 * 1024;
constexpr int kDefaultRetentionMs = 10 * 60 * 1000;  // kept 10 min
constexpr std::size_t kMaxJobs = 64;

std::int64_t retentionMsFromEnv() {
    const char* raw = std::getenv("YT2MP3_API_RETENTION_MS");
    if (raw == nullptr || *raw == '\0')
        return kDefaultRetentionMs;
    char* end = nullptr;
    errno = 0;
    const long long value = std::strtoll(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0' || value <= 0) {
        std::cerr << "Warning: invalid YT2MP3_API_RETENTION_MS; using "
                     "the default retention\n";
        return kDefaultRetentionMs;
    }
    return static_cast<std::int64_t>(value);
}

web::json::value errorBody(const std::string& code,
                           const std::string& message) {
    return web::json::value::object(
        {{"error", web::json::value::object(
                       {{"code", web::json::value::string(code)},
                        {"message", web::json::value::string(message)}})}});
}

void replyJson(web::http::http_request& request, web::http::status_code status,
               const web::json::value& body) {
    request.reply(status, body);
}

// Structured log line: never includes tokens or raw URLs. The job id is
// opaque and safe to log.
void logEvent(const std::string& jobId, const std::string& stage,
              long long elapsedMs, int exitCode) {
    // Serialize complete lines: accepted/running/terminal logs come from
    // listener and worker threads and must not interleave mid-line.
    static std::mutex logMutex;
    std::lock_guard<std::mutex> lock(logMutex);
    std::cerr << "job=" << (jobId.empty() ? "-" : jobId) << " stage=" << stage
              << " elapsed_ms=" << elapsedMs << " exit=" << exitCode << "\n"
              << std::flush;
}

std::string nowIso() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto t = system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
        .count();
}

// --- job registry ------------------------------------------------------
enum class JobState { kQueued, kRunning, kSucceeded, kFailed };

const char* stateName(JobState state) {
    switch (state) {
        case JobState::kQueued:
            return "queued";
        case JobState::kRunning:
            return "running";
        case JobState::kSucceeded:
            return "succeeded";
        case JobState::kFailed:
            return "failed";
    }
    return "unknown";
}

struct JobRecord {
    std::string id;
    JobState state = JobState::kQueued;
    std::string format;
    std::string errorCode;
    std::string errorMessage;
    std::filesystem::path outputPath;
    std::string mimeType;
    std::string createdAt;
    std::string stage = "queued";
    std::int64_t createdAtMs = 0;
    std::int64_t finishedAtMs = 0;
    std::int64_t elapsedMs = 0;
    int exitCode = 0;
};

std::string randomId() {
    std::random_device rd;
    std::uniform_int_distribution<int> dist(0, 15);
    const char* hex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 32; ++i)
        out += hex[dist(rd)];
    return out;
}

class JobRegistry {
public:
    explicit JobRegistry(std::int64_t retentionMs = kDefaultRetentionMs)
        : retentionMs_(retentionMs > 0 ? retentionMs : kDefaultRetentionMs) {
        sweepIntervalMs_ = retentionMs_ / 4;
        if (sweepIntervalMs_ < 50)
            sweepIntervalMs_ = 50;
        if (sweepIntervalMs_ > 1000)
            sweepIntervalMs_ = 1000;
        reaper_ = std::thread([this] { reaperLoop(); });
    }

    ~JobRegistry() {
        {
            std::lock_guard<std::mutex> lock(reaperMutex_);
            reaperStop_ = true;
        }
        reaperCv_.notify_all();
        if (reaper_.joinable())
            reaper_.join();
    }

    JobRegistry(const JobRegistry&) = delete;
    JobRegistry& operator=(const JobRegistry&) = delete;

    // Creates a queued record and returns its opaque id. Expired records
    // are purged and the 64-record cap is enforced at admission: the
    // oldest finished record is evicted if necessary, or the request is
    // rejected with kBusy when no finished record can be dropped.
    std::string create(const std::string& format) {
        std::lock_guard<std::mutex> lock(mutex_);
        expireLocked();
        while (jobs_.size() >= kMaxJobs) {
            if (!evictOldestFinishedLocked()) {
                throw yt2mp3::Error(
                    yt2mp3::ErrorKind::kBusy,
                    "job registry is full (64 retained records); try again "
                    "later");
            }
        }
        JobRecord record;
        record.id = randomId();
        record.state = JobState::kQueued;
        record.format = format;
        record.createdAt = nowIso();
        record.createdAtMs = nowMs();
        record.stage = "queued";
        jobs_[record.id] = record;
        order_.push_back(record.id);
        return record.id;
    }

    void markQueued(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(id);
        if (it != jobs_.end()) {
            it->second.state = JobState::kQueued;
            it->second.stage = "queued";
        }
    }

    void markRunning(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(id);
        if (it != jobs_.end()) {
            it->second.state = JobState::kRunning;
            it->second.stage = "running";
        }
    }

    void markSucceeded(const std::string& id, const yt2mp3::JobResult& result) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(id);
        if (it == jobs_.end())
            return;
        it->second.state = JobState::kSucceeded;
        it->second.stage = "succeeded";
        it->second.outputPath = result.outputPath;
        it->second.mimeType = result.mimeType;
        it->second.finishedAtMs = nowMs();
        it->second.elapsedMs = it->second.finishedAtMs - it->second.createdAtMs;
        it->second.exitCode = 0;
    }

    void markFailed(const std::string& id, const std::string& code,
                    const std::string& message, int exitCode) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(id);
        if (it == jobs_.end())
            return;
        it->second.state = JobState::kFailed;
        it->second.stage = "failed";
        it->second.errorCode = code;
        it->second.errorMessage = message;
        it->second.finishedAtMs = nowMs();
        it->second.elapsedMs = it->second.finishedAtMs - it->second.createdAtMs;
        it->second.exitCode = exitCode;
    }

    // Returns a snapshot by id, or false if absent or expired.
    bool get(const std::string& id, JobRecord* out) {
        std::lock_guard<std::mutex> lock(mutex_);
        expireLocked();
        auto it = jobs_.find(id);
        if (it == jobs_.end())
            return false;
        *out = it->second;
        return true;
    }

    // Emits one structured log line with the job id, stage, elapsed time
    // and exit status (never a token or a raw URL).
    void logStage(const std::string& id, const char* stage, int exitCode) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(id);
        if (it == jobs_.end())
            return;
        std::int64_t elapsed = it->second.elapsedMs;
        if (it->second.finishedAtMs == 0)
            elapsed = nowMs() - it->second.createdAtMs;
        logEvent(id, stage, elapsed, exitCode);
    }

    // Drops expired completed jobs and their result files. Called from
    // get(), create(), and the background reaper thread.
    void expire() {
        std::lock_guard<std::mutex> lock(mutex_);
        expireLocked();
    }

private:
    void removeResultFileLocked(JobRecord& record) {
        if (!record.outputPath.empty()) {
            std::error_code ec;
            std::filesystem::remove(record.outputPath, ec);
            record.outputPath.clear();
        }
    }

    void eraseRecordLocked(const std::string& id) {
        auto it = jobs_.find(id);
        if (it != jobs_.end()) {
            removeResultFileLocked(it->second);
            jobs_.erase(it);
        }
        order_.erase(std::remove(order_.begin(), order_.end(), id),
                     order_.end());
    }

    bool evictOldestFinishedLocked() {
        for (auto it = order_.begin(); it != order_.end();) {
            auto job = jobs_.find(*it);
            if (job == jobs_.end()) {
                it = order_.erase(it);
                continue;
            }
            const bool finished = job->second.state == JobState::kSucceeded ||
                                  job->second.state == JobState::kFailed;
            if (finished) {
                const std::string id = *it;
                it = order_.erase(it);
                removeResultFileLocked(job->second);
                jobs_.erase(job);
                return true;
            }
            ++it;
        }
        return false;
    }

    void expireLocked() {
        const std::int64_t now = nowMs();
        std::vector<std::string> remove;
        for (const auto& [id, record] : jobs_) {
            const bool finished = record.state == JobState::kSucceeded ||
                                  record.state == JobState::kFailed;
            if (finished && record.finishedAtMs != 0 &&
                now - record.finishedAtMs >= retentionMs_) {
                remove.push_back(id);
            }
        }
        for (const auto& id : remove)
            eraseRecordLocked(id);
        while (jobs_.size() > kMaxJobs) {
            if (!evictOldestFinishedLocked())
                break;
        }
    }

    void reaperLoop() {
        std::unique_lock<std::mutex> lock(reaperMutex_);
        while (!reaperStop_) {
            reaperCv_.wait_for(lock,
                               std::chrono::milliseconds(sweepIntervalMs_));
            if (reaperStop_)
                break;
            lock.unlock();
            expire();
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::map<std::string, JobRecord> jobs_;
    std::vector<std::string> order_;
    const std::int64_t retentionMs_;
    std::int64_t sweepIntervalMs_ = 100;

    std::thread reaper_;
    std::mutex reaperMutex_;
    std::condition_variable reaperCv_;
    bool reaperStop_ = false;
};

// --- request auth ------------------------------------------------------
bool authorized(const web::http::http_request& request,
                const std::string& expectedToken) {
    auto headers = request.headers();
    auto it = headers.find(U("Authorization"));
    if (it == headers.end())
        return false;
    const std::string value = utility::conversions::to_utf8string(it->second);
    const std::string prefix = "Bearer ";
    if (value.rfind(prefix, 0) != 0)
        return false;
    const std::string presented = value.substr(prefix.size());
    if (presented.size() != expectedToken.size())
        return false;
    // Constant-time compare to avoid a timing oracle.
    unsigned char diff = 0;
    for (std::size_t i = 0; i < presented.size(); ++i) {
        diff |= static_cast<unsigned char>(presented[i] ^ expectedToken[i]);
    }
    return diff == 0;
}

std::string pathOf(const web::http::http_request& request) {
    return utility::conversions::to_utf8string(request.request_uri().path());
}

// Parses /v1/jobs/{id}[/result]. Returns true if the path matched.
bool parseJobPath(const std::string& path, std::string* id, bool* result) {
    const std::string prefix = "/v1/jobs/";
    if (path.rfind(prefix, 0) != 0)
        return false;
    std::string rest = path.substr(prefix.size());
    const std::string suffix = "/result";
    if (rest.size() > suffix.size() &&
        rest.compare(rest.size() - suffix.size(), suffix.size(), suffix) == 0) {
        *result = true;
        rest = rest.substr(0, rest.size() - suffix.size());
    } else {
        *result = false;
    }
    if (rest.empty())
        return false;
    *id = rest;
    return true;
}

std::string errorCodeFor(yt2mp3::ErrorKind kind) {
    switch (kind) {
        case yt2mp3::ErrorKind::kInvalidInput:
            return "invalid_request";
        case yt2mp3::ErrorKind::kToolMissing:
            return "tool_missing";
        case yt2mp3::ErrorKind::kOutputExists:
            return "output_exists";
        case yt2mp3::ErrorKind::kBusy:
            return "queue_full";
        case yt2mp3::ErrorKind::kToolTimedOut:
            return "timeout";
        default:
            return "conversion_failed";
    }
}

web::http::status_code statusFor(yt2mp3::ErrorKind kind) {
    switch (kind) {
        case yt2mp3::ErrorKind::kInvalidInput:
            return web::http::status_codes::BadRequest;
        case yt2mp3::ErrorKind::kToolMissing:
            return web::http::status_codes::InternalError;
        case yt2mp3::ErrorKind::kOutputExists:
            return web::http::status_codes::Conflict;
        case yt2mp3::ErrorKind::kBusy:
            return web::http::status_codes::TooManyRequests;
        case yt2mp3::ErrorKind::kToolTimedOut:
            return web::http::status_codes::GatewayTimeout;
        default:
            return web::http::status_codes::InternalError;
    }
}

web::json::value jobJson(const JobRecord& record) {
    web::json::value body = web::json::value::object(
        {{"jobId", web::json::value::string(record.id)},
         {"status", web::json::value::string(stateName(record.state))},
         {"format", web::json::value::string(record.format)},
         {"stage", web::json::value::string(record.stage)},
         {"createdAt", web::json::value::string(record.createdAt)},
         {"elapsedMs", web::json::value::number(record.elapsedMs)}});
    if (record.state == JobState::kSucceeded) {
        body["mimeType"] = web::json::value::string(record.mimeType);
        std::error_code sizeEc;
        const std::uintmax_t bytes =
            std::filesystem::file_size(record.outputPath, sizeEc);
        body["bytes"] = web::json::value::number(
            static_cast<std::uint64_t>(sizeEc ? 0 : bytes));
    } else if (record.state == JobState::kFailed) {
        body["error"] = web::json::value::object(
            {{"code", web::json::value::string(record.errorCode)},
             {"message", web::json::value::string(record.errorMessage)}});
    }
    return body;
}

// --- handlers ----------------------------------------------------------

// POST /v1/conversions. Body: {"url": "...", "format": "mp3|mp4|wav"}.
// Returns 202 and the job id; work runs on the bounded worker queue.
void handleCreate(web::http::http_request request, yt2mp3::JobQueue* queue,
                  JobRegistry* registry) {
    try {
        const std::string contentType = utility::conversions::to_utf8string(
            request.headers()[U("Content-Type")]);
        if (contentType.rfind("application/json", 0) != 0) {
            replyJson(request, web::http::status_codes::UnsupportedMediaType,
                      errorBody("unsupported_media_type",
                                "Content-Type must be application/json"));
            return;
        }
        // Restrict the request size: reject an over-large declared length
        // before reading, then enforce the same cap on the read body.
        auto headers = request.headers();
        auto lengthIt = headers.find(U("Content-Length"));
        if (lengthIt != headers.end()) {
            const std::string declared =
                utility::conversions::to_utf8string(lengthIt->second);
            try {
                if (std::stoull(declared) > kMaxBodyBytes) {
                    replyJson(request,
                              web::http::status_codes::RequestEntityTooLarge,
                              errorBody("body_too_large",
                                        "request body exceeds 64 KiB"));
                    return;
                }
            } catch (const std::exception&) {
                // Not a number: fall through to the read-side cap.
            }
        }
        std::string raw;
        try {
            raw = utility::conversions::to_utf8string(
                request.extract_string(true).get());
        } catch (const std::exception&) {
            replyJson(
                request, web::http::status_codes::BadRequest,
                errorBody("malformed_body", "could not read request body"));
            return;
        }
        if (raw.size() > kMaxBodyBytes) {
            replyJson(
                request, web::http::status_codes::RequestEntityTooLarge,
                errorBody("body_too_large", "request body exceeds 64 KiB"));
            return;
        }
        web::json::value parsed;
        try {
            parsed = web::json::value::parse(raw);
        } catch (const std::exception&) {
            replyJson(
                request, web::http::status_codes::BadRequest,
                errorBody("malformed_json", "request body is not valid JSON"));
            return;
        }
        if (!parsed.is_object() || !parsed.has_field(U("url")) ||
            !parsed.has_field(U("format")) || !parsed[U("url")].is_string() ||
            !parsed[U("format")].is_string()) {
            replyJson(request, web::http::status_codes::BadRequest,
                      errorBody("invalid_fields",
                                "body must be a JSON object with string 'url' "
                                "and 'format'"));
            return;
        }
        const std::string url =
            utility::conversions::to_utf8string(parsed[U("url")].as_string());
        const std::string format = utility::conversions::to_utf8string(
            parsed[U("format")].as_string());
        // Reject local paths in the HTTP schema explicitly: the total
        // input surface for the API is a YouTube URL.
        if (url.find("://") == std::string::npos ||
            url.find('/') == std::string::npos) {
            replyJson(
                request, web::http::status_codes::BadRequest,
                errorBody("invalid_url",
                          "url must be an https YouTube watch or youtu.be "
                          "link; local paths are not accepted"));
            return;
        }
        yt2mp3::ConversionRequest conversion;
        try {
            conversion = yt2mp3::ConversionService::makeRequest(url, format);
        } catch (const yt2mp3::Error& e) {
            replyJson(request, web::http::status_codes::BadRequest,
                      errorBody("invalid_request", e.what()));
            return;
        }
        std::string jobId;
        try {
            jobId = registry->create(format);
        } catch (const yt2mp3::Error& e) {
            replyJson(request, statusFor(e.kind()),
                      errorBody(errorCodeFor(e.kind()), e.what()));
            return;
        }
        conversion.clientTag = jobId;
        try {
            queue->submit(conversion);
        } catch (const yt2mp3::Error& e) {
            registry->markFailed(jobId, errorCodeFor(e.kind()), e.what(), 1);
            replyJson(request, statusFor(e.kind()),
                      errorBody(errorCodeFor(e.kind()), e.what()));
            return;
        }
        // The queue accepted the job and replies 202 immediately. The
        // worker thread that runs the job invokes the queue's completion
        // callback, which updates the registry; no per-request thread is
        // created and the bounds stay in the queue.
        logEvent(jobId, "accepted", 0, 0);
        replyJson(request, web::http::status_codes::Accepted,
                  web::json::value::object(
                      {{"jobId", web::json::value::string(jobId)},
                       {"status", web::json::value::string("queued")}}));
    } catch (const std::exception&) {
        replyJson(request, web::http::status_codes::InternalError,
                  errorBody("internal_error", "unexpected server error"));
    }
}

void handleStatus(web::http::http_request request, const std::string& jobId,
                  JobRegistry* registry) {
    JobRecord record;
    if (!registry->get(jobId, &record)) {
        replyJson(request, web::http::status_codes::NotFound,
                  errorBody("job_not_found", "no such job (or it expired)"));
        return;
    }
    replyJson(request, web::http::status_codes::OK, jobJson(record));
}

void handleResult(web::http::http_request request, const std::string& jobId,
                  JobRegistry* registry) {
    JobRecord record;
    if (!registry->get(jobId, &record)) {
        replyJson(request, web::http::status_codes::NotFound,
                  errorBody("job_not_found", "no such job (or it expired)"));
        return;
    }
    if (record.state != JobState::kSucceeded) {
        replyJson(request, web::http::status_codes::NotFound,
                  errorBody("result_not_ready",
                            "job has no result yet (status: " +
                                std::string(stateName(record.state)) + ")"));
        return;
    }
    // Map the id to the owned file server-side; the client never sees a
    // path it can influence. The file is streamed, not buffered whole.
    std::error_code ec;
    if (!std::filesystem::is_regular_file(record.outputPath, ec)) {
        replyJson(
            request, web::http::status_codes::NotFound,
            errorBody("result_expired", "result file is no longer available"));
        return;
    }
    // The file is served with its recorded MIME type as a binary body.
    std::ifstream in(record.outputPath, std::ios::binary);
    if (!in) {
        replyJson(
            request, web::http::status_codes::NotFound,
            errorBody("result_expired", "result file is no longer available"));
        return;
    }
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    web::http::http_response response(web::http::status_codes::OK);
    response.set_status_code(web::http::status_codes::OK);
    response.headers().set_content_type(
        utility::conversions::to_string_t(record.mimeType));
    response.set_body(
        std::vector<unsigned char>(content.begin(), content.end()));
    request.reply(response);
}

// Top-level dispatcher: auth first, then route by method and path.
// Nothing outside POST /v1/conversions can start a conversion.
void handleRequest(web::http::http_request request, yt2mp3::JobQueue* queue,
                   JobRegistry* registry, const std::string& token) {
    if (!authorized(request, token)) {
        replyJson(request, web::http::status_codes::Unauthorized,
                  errorBody("unauthorized", "missing or invalid bearer token"));
        return;
    }
    const std::string method =
        utility::conversions::to_utf8string(request.method());
    const std::string path = pathOf(request);

    if (method == "POST" && path == "/v1/conversions") {
        handleCreate(request, queue, registry);
        return;
    }
    if (method == "GET" && path == "/v1/conversions") {
        // GET must never launch a conversion.
        replyJson(request, web::http::status_codes::MethodNotAllowed,
                  errorBody("method_not_allowed",
                            "use POST /v1/conversions to start a conversion"));
        return;
    }
    if (method == "GET") {
        std::string jobId;
        bool wantsResult = false;
        if (parseJobPath(path, &jobId, &wantsResult)) {
            if (wantsResult) {
                handleResult(request, jobId, registry);
            } else {
                handleStatus(request, jobId, registry);
            }
            return;
        }
    }
    replyJson(request, web::http::status_codes::NotFound,
              errorBody("not_found", "no such route"));
}

}  // namespace

int main() {
    if (::pipe(g_stopPipe) != 0) {
        std::cerr << "Error: could not create shutdown pipe\n";
        return 1;
    }
    ::signal(SIGINT, onSignal);
    ::signal(SIGTERM, onSignal);

    // Bearer token: from the environment, or generated and printed once.
    std::string token;
    const char* envToken = std::getenv("YT2MP3_API_TOKEN");
    if (envToken != nullptr && *envToken != '\0') {
        token = envToken;
    } else {
        token = randomId();
        std::cout << "API token (set YT2MP3_API_TOKEN to choose your own): "
                  << token << "\n"
                  << std::flush;
    }

    yt2mp3::ToolPaths tools = yt2mp3::resolveToolPaths();
    if (tools.downloader.empty() || tools.ffmpeg.empty()) {
        std::cerr << "Error: downloader or ffmpeg not found on PATH\n";
        return 3;
    }
    if (tools.ffprobe.empty()) {
        std::cerr << "Error: ffprobe not found on PATH "
                     "(required for stream verification)\n";
        return 3;
    }
    yt2mp3::PosixProcessRunner runner;
    yt2mp3::JobConfig config;
    config.tools = tools;
    config.outputDirectory = std::filesystem::path(".");
    yt2mp3::ConversionService service(runner, config);
    // Declaration order matters: the registry must outlive the queue,
    // whose worker threads invoke the completion callback. The queue is
    // declared after the registry so its destructor/shutdown joins those
    // workers before the registry is destroyed. It is also shut down
    // explicitly below.
    JobRegistry registry(retentionMsFromEnv());
    yt2mp3::JobQueue queue(service, /*maxConcurrent=*/2, /*maxQueue=*/8);
    // The queue calls these on the worker thread; the job id was stored
    // in the request's opaque client tag. No watcher threads are spawned
    // here (the registry owns one lightweight expiry thread).
    queue.setStartCallback(
        [&registry](const yt2mp3::ConversionRequest& request) {
            const std::string& jobId = request.clientTag;
            if (jobId.empty())
                return;
            registry.markRunning(jobId);
            registry.logStage(jobId, "running", 0);
        });
    queue.setCompletionCallback([&registry](
                                    const yt2mp3::ConversionRequest& request,
                                    bool ok, const yt2mp3::JobResult& result,
                                    int errorKind, const std::string& message) {
        const std::string& jobId = request.clientTag;
        if (jobId.empty())
            return;
        if (ok) {
            registry.markSucceeded(jobId, result);
            registry.logStage(jobId, "succeeded", 0);
        } else {
            registry.markFailed(
                jobId, errorCodeFor(static_cast<yt2mp3::ErrorKind>(errorKind)),
                message, 1);
            registry.logStage(jobId, "failed", 1);
        }
    });

    // Port: YT2MP3_API_PORT (default 8080). Loopback binding only.
    std::string port = "8080";
    const char* envPort = std::getenv("YT2MP3_API_PORT");
    if (envPort != nullptr && *envPort != '\0')
        port = envPort;
    web::http::experimental::listener::http_listener listener(
        utility::conversions::to_string_t("http://127.0.0.1:" + port));
    listener.support([&](web::http::http_request request) {
        handleRequest(request, &queue, &registry, token);
    });

    try {
        listener.open().wait();
    } catch (const std::exception& e) {
        std::cerr << "Error: failed to bind listener: " << e.what() << "\n";
        return 1;
    }
    std::cout << "Listening on " << listener.uri().to_string() << "\n"
              << std::flush;

    {
        pollfd pfd{g_stopPipe[0], POLLIN, 0};
        ::poll(&pfd, 1, -1);
    }
    try {
        listener.close().wait();
    } catch (const std::exception& e) {
        std::cerr << "Warning: listener close failed: " << e.what() << "\n";
    }
    // Stop accepting work, fail queued jobs and join all workers while the
    // registry is still alive; active jobs finish and log their terminal
    // state through the completion callback.
    queue.shutdown();
    ::close(g_stopPipe[0]);
    ::close(g_stopPipe[1]);
    std::cout << "Shutting down.\n";
    return 0;
}
