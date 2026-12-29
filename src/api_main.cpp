// API entry point (BUILD_API only). Separate main from the CLI; the two
// binaries share only the core library. The listener is bound only after
// tools are resolved, and the process blocks on a self-pipe until
// SIGINT/SIGTERM, then closes the listener and exits. A bind failure
// exits nonzero.
//
// Conversions never run on a listener thread. The handler validates the
// request once (URL -> ID, format -> enum), submits it to a bounded
// worker queue, and waits for that job's future before replying. The
// queue has a fixed number of concurrent slots and a finite waiting
// room; a saturated queue answers 429. The P1 lifecycle (POST
// /v1/conversions, job IDs, auth) replaces the response shape; this
// build proves the lifecycle and the bounded queue.
#include "yt2mp3_core.h"

#include <cpprest/http_listener.h>
#include <cpprest/json.h>

#include <csignal>
#include <filesystem>
#include <iostream>
#include <poll.h>
#include <string>
#include <unistd.h>

namespace {

// Self-pipe for shutdown. The signal handler only writes one byte to
// the pipe's write end, which is async-signal-safe; main() blocks on
// poll() for readability and then closes the listener. (The previous
// version locked a mutex and notified a condition variable from the
// handler, which is not async-signal-safe.)
int g_stopPipe[2] = {-1, -1};

void onSignal(int) {
    const char byte = 1;
    if (g_stopPipe[1] >= 0) {
        ::write(g_stopPipe[1], &byte, 1);
    }
}

// cpprestsdk 2.10 uses web::http::http_request as the handler argument
// type; web::http::experimental::listener::http_request does not exist.
void handleRequest(web::http::http_request request, yt2mp3::JobQueue* queue) {
    auto vars = web::http::uri::split_query(request.request_uri().query());
    auto urlIt = vars.find(U("url"));
    auto formatIt = vars.find(U("format"));
    if (urlIt == vars.end() || formatIt == vars.end()) {
        request.reply(web::http::status_codes::BadRequest,
                      U("Missing url or format"));
        return;
    }
    std::string url = utility::conversions::to_utf8string(urlIt->second);
    std::string format =
        utility::conversions::to_utf8string(formatIt->second);
    // Parse once, at the boundary. The service receives the parsed
    // request, never the raw strings.
    yt2mp3::ConversionRequest conversion;
    try {
        conversion = yt2mp3::ConversionService::makeRequest(url, format);
    } catch (const yt2mp3::Error& e) {
        request.reply(web::http::status_codes::BadRequest,
                      web::json::value::object(
                          {{"error", web::json::value::string(e.what())}}));
        return;
    }
    try {
        std::shared_future<yt2mp3::JobResult> future = queue->submit(conversion);
        yt2mp3::JobResult result = future.get();
        request.reply(web::http::status_codes::OK,
                      web::json::value::object(
                          {{"videoId", web::json::value::string(result.videoId)},
                           {"path", web::json::value::string(
                                        result.outputPath.string())},
                           {"mimeType",
                            web::json::value::string(result.mimeType)}}));
    } catch (const yt2mp3::Error& e) {
        auto status = web::http::status_codes::InternalError;
        if (e.kind() == yt2mp3::ErrorKind::kInvalidInput) {
            status = web::http::status_codes::BadRequest;
        } else if (e.kind() == yt2mp3::ErrorKind::kOutputExists) {
            status = web::http::status_codes::Conflict;
        } else if (e.kind() == yt2mp3::ErrorKind::kBusy) {
            status = web::http::status_codes::TooManyRequests;
        }
        request.reply(status, web::json::value::object(
                                  {{"error", web::json::value::string(e.what())}}));
    } catch (const std::exception& e) {
        request.reply(web::http::status_codes::InternalError,
                      web::json::value::object(
                          {{"error", web::json::value::string(e.what())}}));
    }
}

}  // namespace

int main() {
    if (::pipe(g_stopPipe) != 0) {
        std::cerr << "Error: could not create shutdown pipe\n";
        return 1;
    }
    ::signal(SIGINT, onSignal);
    ::signal(SIGTERM, onSignal);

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
    // Bounded: 2 conversions at once, 8 more may wait; beyond that the
    // handler answers 429 instead of piling up unbounded work.
    yt2mp3::JobQueue queue(service, /*maxConcurrent=*/2, /*maxQueue=*/8);

    web::http::experimental::listener::http_listener listener(
        U("http://localhost:8080"));
    listener.support(web::http::methods::GET,
                     [&](web::http::http_request request) {
                         handleRequest(request, &queue);
                     });

    try {
        listener.open().wait();
    } catch (const std::exception& e) {
        std::cerr << "Error: failed to bind listener: " << e.what() << "\n";
        return 1;
    }
    std::cout << "Listening on " << listener.uri().to_string() << "\n"
              << std::flush;

    // Block until a termination signal writes to the self-pipe, then
    // close the listener so the port is released before exit.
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
