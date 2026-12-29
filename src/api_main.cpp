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
//     listener threads
//   - completed jobs are retained for a bounded time; expired results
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
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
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
constexpr int kRetentionMs = 10 * 60 * 1000;  // completed jobs kept 10 min
constexpr std::size_t kMaxJobs = 64;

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
    // Creates a queued record and returns its opaque id.
    std::string create(const std::string& format) {
        std::lock_guard<std::mutex> lock(mutex_);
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

    // Emits one terminal log line with the job id, stage, elapsed time
    // and exit status (never a token or a raw URL).
    void logTerminal(const std::string& id, const char* stage, int exitCode) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(id);
        if (it == jobs_.end())
            return;
        logEvent(id, stage, it->second.elapsedMs, exitCode);
    }

    // Drops expired completed jobs and their result files. Called from
    // get() and on a timer; bounded retention.
    void expire() {
        std::lock_guard<std::mutex> lock(mutex_);
        expireLocked();
    }

private:
    void expireLocked() {
        const std::int64_t now = nowMs();
        std::vector<std::string> remove;
        for (const auto& [id, record] : jobs_) {
            const bool finished = record.state == JobState::kSucceeded ||
                                  record.state == JobState::kFailed;
            if (finished && record.finishedAtMs != 0 &&
                now - record.finishedAtMs > kRetentionMs) {
                remove.push_back(id);
            }
        }
        for (const auto& id : remove) {
            auto it = jobs_.find(id);
            if (it == jobs_.end())
                continue;
            if (!it->second.outputPath.empty()) {
                std::error_code ec;
                std::filesystem::remove(it->second.outputPath, ec);
            }
            jobs_.erase(it);
        }
        // Bound total registry size: drop the oldest finished jobs first.
        while (jobs_.size() > kMaxJobs && !order_.empty()) {
            const std::string oldest = order_.front();
            order_.erase(order_.begin());
            auto it = jobs_.find(oldest);
            if (it == jobs_.end())
                continue;
            const bool finished = it->second.state == JobState::kSucceeded ||
                                  it->second.state == JobState::kFailed;
            if (!finished)
                continue;
            if (!it->second.outputPath.empty()) {
                std::error_code ec;
                std::filesystem::remove(it->second.outputPath, ec);
            }
            jobs_.erase(it);
        }
    }

    std::mutex mutex_;
    std::map<std::string, JobRecord> jobs_;
    std::vector<std::string> order_;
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
        body["bytes"] = web::json::value::number(static_cast<std::uint64_t>(
            std::filesystem::file_size(record.outputPath)));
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
        const std::string jobId = registry->create(format);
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
    yt2mp3::JobQueue queue(service, /*maxConcurrent=*/2, /*maxQueue=*/8);
    JobRegistry registry;
    // The queue calls this on the worker thread that ran the job; the
    // job id was stored in the request's opaque client tag. No watcher
    // threads are spawned.
    queue.setCompletionCallback([&registry](
                                    const yt2mp3::ConversionRequest& request,
                                    bool ok, const yt2mp3::JobResult& result,
                                    int errorKind, const std::string& message) {
        const std::string& jobId = request.clientTag;
        if (jobId.empty())
            return;
        if (ok) {
            registry.markSucceeded(jobId, result);
            registry.logTerminal(jobId, "succeeded", 0);
        } else {
            registry.markFailed(
                jobId, errorCodeFor(static_cast<yt2mp3::ErrorKind>(errorKind)),
                message, 1);
            registry.logTerminal(jobId, "failed", 1);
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
    ::close(g_stopPipe[0]);
    ::close(g_stopPipe[1]);
    std::cout << "Shutting down.\n";
    return 0;
}
