// Service tests against a recording fake runner. No network, no real
// ffmpeg/yt-dlp. The fake materialises the files the real tools would
// produce, so publish, no-clobber, cleanup and stream-verification paths
// are exercised for real.
#include "yt2mp3_core.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;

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

bool containsArg(const std::vector<std::string>& argv, const std::string& arg) {
    return std::find(argv.begin(), argv.end(), arg) != argv.end();
}

std::size_t argIndex(const std::vector<std::string>& argv,
                     const std::string& arg) {
    auto it = std::find(argv.begin(), argv.end(), arg);
    return it == argv.end() ? std::string::npos
                            : static_cast<std::size_t>(it - argv.begin());
}

std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    return content;
}

void writeFile(const fs::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}

struct RecordedCall {
    yt2mp3::ProcessRequest request;
};

class FakeRunner : public yt2mp3::ProcessRunner {
public:
    enum class Mode {
        kSucceed,        // produce the requested download / output.* and exit 0
        kDownloadFail,   // download exits 1
        kConvertFail,    // convert exits 1
        kSpawnFail,      // every call fails to spawn
        kTimeout,        // every call times out
        kMissingOutput,  // exits 0 but writes nothing
        kWrongStreams,   // probe reports no audio
        kProbeFail,      // probe exits 1 (verification must be fatal)
        kOversized,      // download writes more than the workspace cap
        kProbeOverCapWhileRunning,
        kProbeOverCapOnExit,
        kWrongCodecs,  // mp4 copy probe reports mp3 audio until fallback runs
    };
    Mode mode = Mode::kSucceed;
    std::vector<RecordedCall> calls;
    bool probeAborted = false;
    bool mp4FallbackRan = false;

    // Optional gate: when closed, run() blocks until openGate() is
    // called, letting a test observe the queue while a job is in flight.
    void closeGate() {
        std::lock_guard<std::mutex> lock(gateMutex_);
        gateOpen_ = false;
    }
    void openGate() {
        {
            std::lock_guard<std::mutex> lock(gateMutex_);
            gateOpen_ = true;
        }
        gateCv_.notify_all();
    }

    yt2mp3::ProcessResult run(const yt2mp3::ProcessRequest& request) override {
        {
            std::unique_lock<std::mutex> lock(gateMutex_);
            gateCv_.wait(lock, [this] { return gateOpen_; });
        }
        {
            std::lock_guard<std::mutex> lock(callsMutex_);
            calls.push_back({request});
        }
        yt2mp3::ProcessResult result;
        if (mode == Mode::kSpawnFail) {
            result.spawnFailed = true;
            return result;
        }
        if (mode == Mode::kTimeout) {
            result.timedOut = true;
            result.exitCode = -1;
            return result;
        }
        const bool isProbe =
            !request.argv.empty() &&
            request.argv[0].find("ffprobe") != std::string::npos;
        if (isProbe) {
            if (mode == Mode::kProbeFail) {
                result.exitCode = 1;
                result.stderrCaptured = "ffprobe: Invalid data found";
                return result;
            }
            result.exitCode = 0;
            // The staged filename tells the fake what the real ffprobe
            // would report for each format. Lines are CSV (type,codec).
            const std::string& target = request.argv.back();
            if (mode == Mode::kWrongStreams) {
                result.stdoutCaptured = "video\n";
            } else if (target.find(".mp4") != std::string::npos) {
                if (mode == Mode::kWrongCodecs && !mp4FallbackRan) {
                    result.stdoutCaptured = "video,h264\naudio,mp3\n";
                } else {
                    result.stdoutCaptured = "video,h264\naudio,aac\n";
                }
            } else if (target.find(".wav") != std::string::npos) {
                result.stdoutCaptured = "audio,pcm_s16le\n";
            } else {
                result.stdoutCaptured = "audio,mp3\n";
            }
            if (mode == Mode::kProbeOverCapWhileRunning ||
                mode == Mode::kProbeOverCapOnExit) {
                writeFile(request.diagnosticsDirectory / "stderr.log",
                          std::string(4096, 'x'));
                if (mode == Mode::kProbeOverCapWhileRunning &&
                    request.onProgress && !request.onProgress()) {
                    probeAborted = true;
                    result.aborted = true;
                    result.exitCode = 128 + 15;
                }
            }
            return result;
        }
        const bool isDownload =
            !request.argv.empty() &&
            request.argv[0].find("yt-dlp") != std::string::npos;
        if (isDownload) {
            if (mode == Mode::kDownloadFail) {
                result.exitCode = 1;
                result.stderrCaptured = "download boom";
                return result;
            }
            if (mode == Mode::kMissingOutput) {
                result.exitCode = 0;
                return result;
            }
            std::size_t oIndex = argIndex(request.argv, "-o");
            if (oIndex != std::string::npos &&
                oIndex + 1 < request.argv.size()) {
                // yt-dlp expands %(ext)s in the output template. Audio
                // extraction yields .wav; video yields .mp4.
                const bool audioOnly =
                    containsArg(request.argv, "--extract-audio");
                std::string templateStr = request.argv[oIndex + 1];
                const std::string token = "%(ext)s";
                const std::string ext = audioOnly ? "wav" : "mp4";
                std::size_t pos = templateStr.find(token);
                while (pos != std::string::npos) {
                    templateStr.replace(pos, token.size(), ext);
                    pos = templateStr.find(token, pos + ext.size());
                }
                fs::path target(templateStr);
                if (mode == Mode::kOversized) {
                    // Grow past the cap while "running", then report
                    // aborted (as the real runner would when the
                    // onProgress hook trips).
                    writeFile(target, std::string(4096, 'x'));
                    result.aborted = true;
                    result.exitCode = 128 + 15;
                    return result;
                }
                writeFile(target, "FAKE-VIDEO");
            }
            result.exitCode = 0;
            return result;
        }
        // Conversion: last argv item is the staged output path.
        if (containsArg(request.argv, "libx264"))
            mp4FallbackRan = true;
        if (mode == Mode::kConvertFail) {
            result.exitCode = 2;
            result.stderrCaptured = "convert boom";
            return result;
        }
        if (mode == Mode::kMissingOutput) {
            result.exitCode = 0;
            return result;
        }
        if (!request.argv.empty()) {
            writeFile(request.argv.back(), "FAKE-OUTPUT");
        }
        result.exitCode = 0;
        return result;
    }

private:
    mutable std::mutex gateMutex_;
    std::condition_variable gateCv_;
    bool gateOpen_ = true;
    std::mutex callsMutex_;
};

yt2mp3::JobConfig makeConfig(const fs::path& outputDir, bool withProbe = true) {
    yt2mp3::JobConfig config;
    config.tools.downloader = "/fake/yt-dlp";
    config.tools.ffmpeg = "/fake/ffmpeg";
    if (withProbe)
        config.tools.ffprobe = "/fake/ffprobe";
    config.outputDirectory = outputDir;
    config.downloadTimeoutMs = 1000;
    config.convertTimeoutMs = 1000;
    return config;
}

void expectError(yt2mp3::ConversionService& service, const std::string& url,
                 const std::string& format, yt2mp3::ErrorKind kind,
                 const std::string& label) {
    try {
        service.convert(url, format);
        check(false, label + ": expected error, got success");
    } catch (const yt2mp3::Error& e) {
        check(e.kind() == kind,
              label + ": wrong kind (" +
                  std::to_string(static_cast<int>(e.kind())) + ", wanted " +
                  std::to_string(static_cast<int>(kind)) + ")");
    }
}

void run() {
    const std::string good = "https://www.youtube.com/watch?v=EtOWvxs0AtQ";

    // --- Happy path: argv is exact, no shell, canonical URL, fixed names.
    {
        FakeRunner fake;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        auto result = service.convert(good, "mp3");
        check(result.videoId == "EtOWvxs0AtQ", "happy path video id");
        check(result.mimeType == "audio/mpeg", "happy path mime type");
        check(result.outputPath.filename() == "output_EtOWvxs0AtQ.mp3",
              "happy path filename");
        check(readFile(result.outputPath) == "FAKE-OUTPUT",
              "published bytes came from staged output");
        check(fake.calls.size() == 3,
              "download + convert + probe = 3 calls (got " +
                  std::to_string(fake.calls.size()) + ")");
        if (fake.calls.size() >= 2) {
            const auto& dl = fake.calls[0].request.argv;
            check(dl[0] == "/fake/yt-dlp", "downloader is first argv item");
            check(containsArg(dl, "--no-playlist"), "playlists disabled");
            check(containsArg(dl, "--extract-audio"), "audio-only for mp3");
            check(dl.back() == "https://www.youtube.com/watch?v=EtOWvxs0AtQ",
                  "canonical URL passed as a single argv item");
            std::size_t oIndex = argIndex(dl, "-o");
            check(oIndex != std::string::npos && oIndex + 1 < dl.size(),
                  "download has -o target");
            if (oIndex != std::string::npos && oIndex + 1 < dl.size()) {
                // The adapter passes an "input.%(ext)s" template; yt-dlp
                // expands the extension (input.wav for audio extraction).
                check(fs::path(dl[oIndex + 1]).filename() == "input.%(ext)s",
                      "download uses the input template");
                check(fs::path(dl[oIndex + 1]).parent_path() ==
                          fs::path(fake.calls[0].request.workingDirectory),
                      "download target is inside the job workspace");
            }
            // The ffmpeg input must be the file the downloader actually
            // produced (the adapter locates it by its input.* name).
            check(fs::path(fake.calls[1].request.argv[4]).filename() ==
                      "input.wav",
                  "ffmpeg reads the file the downloader produced (input.wav)");
            const auto& cv = fake.calls[1].request.argv;
            check(cv[0] == "/fake/ffmpeg", "ffmpeg is first argv item");
            check(containsArg(cv, "-nostdin"), "ffmpeg stdin disabled");
            check(containsArg(cv, "-y"), "ffmpeg overwrite policy explicit");
            check(containsArg(cv, "libmp3lame"), "mp3 encoder");
            check(fs::path(cv.back()).filename() == "output.mp3",
                  "fixed internal staged filename");
            // Working directory must be the per-job workspace, and it must
            // be gone after the job.
            check(!fake.calls[0].request.workingDirectory.empty(),
                  "job has a workspace");
            check(!fs::exists(fake.calls[0].request.workingDirectory),
                  "workspace cleaned up after success");
        }
        fs::remove_all(outDir);
    }

    // --- mp4: full-video download, no audio-only flag, video+audio probe.
    {
        FakeRunner fake;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        auto result = service.convert("https://youtu.be/EtOWvxs0AtQ", "mp4");
        check(result.mimeType == "video/mp4", "mp4 mime type");
        check(!fake.calls.empty() &&
                  !containsArg(fake.calls[0].request.argv, "--extract-audio"),
              "mp4 downloads full video");
        if (!fake.calls.empty()) {
            std::size_t fIndex = argIndex(fake.calls[0].request.argv, "-f");
            check(fIndex != std::string::npos &&
                      fIndex + 1 < fake.calls[0].request.argv.size() &&
                      fake.calls[0].request.argv[fIndex + 1].find(
                          "best[ext=mp4]") != std::string::npos,
                  "mp4 format selector has an mp4/best fallback");
            std::size_t oIndex = argIndex(fake.calls[0].request.argv, "-o");
            check(oIndex != std::string::npos &&
                      oIndex + 1 < fake.calls[0].request.argv.size() &&
                      fs::path(fake.calls[0].request.argv[oIndex + 1])
                              .filename() == "input.%(ext)s",
                  "video download uses the input template");
        }
        check(fake.calls.size() == 3,
              "compatible mp4 needs only download+copy+probe (got " +
                  std::to_string(fake.calls.size()) + ")");
        if (fake.calls.size() >= 3) {
            const auto& cv = fake.calls[1].request.argv;
            const std::size_t vIndex = argIndex(cv, "-c:v");
            const std::size_t aIndex = argIndex(cv, "-c:a");
            check(vIndex != std::string::npos && vIndex + 1 < cv.size() &&
                      cv[vIndex + 1] == "copy",
                  "compatible mp4 video is stream-copied");
            check(aIndex != std::string::npos && aIndex + 1 < cv.size() &&
                      cv[aIndex + 1] == "copy",
                  "compatible AAC audio is stream-copied, not re-encoded");
            check(fake.calls[2].request.argv[0].find("ffprobe") !=
                      std::string::npos,
                  "mp4 copy result is probed");
        }
        fs::remove_all(outDir);
    }

    // --- mp4 fallback: if the copy result does not match H.264+AAC, the
    // documented re-encode runs and the result is probed again.
    {
        FakeRunner fake;
        fake.mode = FakeRunner::Mode::kWrongCodecs;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        auto result = service.convert(
            "https://www.youtube.com/watch?v=EtOWvxs0AtQ", "mp4");
        check(result.mimeType == "video/mp4", "mp4 fallback mime type");
        check(fake.mp4FallbackRan, "mp4 codec mismatch runs fallback");
        check(fake.calls.size() == 5, "mp4 fallback adds convert+probe (got " +
                                          std::to_string(fake.calls.size()) +
                                          ")");
        if (fake.calls.size() >= 5) {
            const auto& copyArgv = fake.calls[1].request.argv;
            const std::size_t aIndex = argIndex(copyArgv, "-c:a");
            check(aIndex != std::string::npos && aIndex + 1 < copyArgv.size() &&
                      copyArgv[aIndex + 1] == "copy",
                  "first mp4 attempt copies audio");
            const auto& fallbackArgv = fake.calls[3].request.argv;
            check(containsArg(fallbackArgv, "libx264"),
                  "fallback re-encodes video to H.264");
            check(containsArg(fallbackArgv, "aac"),
                  "fallback re-encodes audio to AAC");
        }
        check(fs::exists(outDir / "output_EtOWvxs0AtQ.mp4"),
              "mp4 fallback publishes its verified output");
        fs::remove_all(outDir);
    }

    // --- Invalid input starts zero processes.
    {
        FakeRunner fake;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        expectError(service, "https://www.youtube.com/watch?v=abc", "mp3",
                    yt2mp3::ErrorKind::kInvalidInput, "short id");
        expectError(service, good, "ogg", yt2mp3::ErrorKind::kInvalidInput,
                    "unsupported format");
        expectError(service, "https://evil.com/watch?v=EtOWvxs0AtQ", "mp3",
                    yt2mp3::ErrorKind::kInvalidInput, "lookalike host");
        check(fake.calls.empty(), "invalid input starts zero processes");
        fs::remove_all(outDir);
    }

    // --- Existing destination is preserved byte-for-byte.
    {
        FakeRunner fake;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        fs::create_directories(outDir);
        fs::path existing = outDir / "output_EtOWvxs0AtQ.mp3";
        writeFile(existing, "PRE-EXISTING");
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        expectError(service, good, "mp3", yt2mp3::ErrorKind::kOutputExists,
                    "existing file");
        check(readFile(existing) == "PRE-EXISTING",
              "existing file unchanged after collision");
        fs::remove_all(outDir);
    }

    // --- Failure modes leave no published file and no workspace.
    for (const auto& [mode, kind, label] : std::vector<
             std::tuple<FakeRunner::Mode, yt2mp3::ErrorKind, const char*>>{
             {FakeRunner::Mode::kDownloadFail, yt2mp3::ErrorKind::kToolFailed,
              "download failure"},
             {FakeRunner::Mode::kConvertFail, yt2mp3::ErrorKind::kToolFailed,
              "convert failure"},
             {FakeRunner::Mode::kSpawnFail, yt2mp3::ErrorKind::kSpawnFailed,
              "spawn failure"},
             {FakeRunner::Mode::kTimeout, yt2mp3::ErrorKind::kToolTimedOut,
              "timeout"},
             {FakeRunner::Mode::kMissingOutput, yt2mp3::ErrorKind::kToolFailed,
              "missing output"},
             {FakeRunner::Mode::kWrongStreams, yt2mp3::ErrorKind::kToolFailed,
              "wrong streams"},
             {FakeRunner::Mode::kProbeFail, yt2mp3::ErrorKind::kToolFailed,
              "probe failure"},
         }) {
        FakeRunner fake;
        fake.mode = mode;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        expectError(service, good, "mp3", kind, label);
        check(!fs::exists(outDir / "output_EtOWvxs0AtQ.mp3"),
              std::string(label) + ": no partial published file");
        bool workspaceLeft = false;
        for (const auto& call : fake.calls) {
            if (!call.request.workingDirectory.empty() &&
                fs::exists(call.request.workingDirectory)) {
                workspaceLeft = true;
            }
        }
        check(!workspaceLeft, std::string(label) + ": workspace cleaned up");
        fs::remove_all(outDir);
    }

    // --- The workspace size cap trips while the download is running.
    {
        FakeRunner fake;
        fake.mode = FakeRunner::Mode::kOversized;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::JobConfig config = makeConfig(outDir);
        config.maxWorkspaceBytes = 1024;  // fake writes 4096 bytes
        yt2mp3::ConversionService service(fake, config);
        expectError(service, good, "mp3", yt2mp3::ErrorKind::kToolFailed,
                    "workspace size cap");
        check(!fs::exists(outDir / "output_EtOWvxs0AtQ.mp3"),
              "size cap: no partial published file");
        check(fake.calls.size() == 1, "size cap stops the job after download");
        fs::remove_all(outDir);
    }

    // --- A workspace inside the destination directory publishes across
    // filesystems: the staging dir is under the output root, so link(2)
    // is always same-device.
    {
        FakeRunner fake;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        auto result = service.convert(good, "wav");
        // The service canonicalizes its output directory; on macOS
        // /var is a symlink to /private/var, so canonicalize the expected
        // path before comparing.
        const fs::path canonicalOut = fs::weakly_canonical(outDir);
        check(result.outputPath.parent_path() == canonicalOut,
              "published file lands in the output directory");
        check(!fake.calls.empty() &&
                  fs::weakly_canonical(
                      fs::path(fake.calls[0].request.workingDirectory)
                          .parent_path()) == canonicalOut,
              "workspace is inside the destination directory");
        fs::remove_all(outDir);
    }

    // --- A relative output directory must work: the service
    // canonicalizes it, because child processes chdir into the workspace
    // and relative argv paths would otherwise resolve against the wrong
    // base directory.
    {
        FakeRunner fake;
        fs::path scratch = fs::temp_directory_path() / "yt2mp3-test-rel";
        fs::remove_all(scratch);
        fs::create_directories(scratch);
        fs::path previous = fs::current_path();
        fs::current_path(scratch);
        try {
            yt2mp3::ConversionService service(fake, makeConfig("rel-out"));
            auto result = service.convert(good, "mp3");
            check(result.outputPath.is_absolute(),
                  "relative output dir is canonicalized to absolute");
            check(fs::exists(result.outputPath), "relative-dir job publishes");
            check(fake.calls[0].request.workingDirectory.find('/') == 0,
                  "workspace path is absolute");
            fs::remove_all(scratch);
        } catch (...) {
            fs::current_path(previous);
            throw;
        }
        fs::current_path(previous);
    }

    // --- Two jobs for one ID get independent workspaces.
    {
        FakeRunner fake;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        auto first = service.convert(good, "mp3");
        auto second = service.convert(good, "wav");
        check(first.outputPath != second.outputPath,
              "different formats publish different paths");
        check(fake.calls.size() == 6, "two jobs ran (6 calls)");
        if (fake.calls.size() >= 2) {
            check(fake.calls[0].request.workingDirectory !=
                      fake.calls[3].request.workingDirectory,
                  "jobs use distinct workspaces");
        }
        fs::remove_all(outDir);
    }

    // --- A missing downloader is reported on the YouTube path, before
    // any process starts. (A local-file job needs no downloader, so
    // construction itself accepts an empty downloader.)
    {
        FakeRunner fake;
        yt2mp3::JobConfig config;
        config.tools.downloader = "";
        config.tools.ffmpeg = "/fake/ffmpeg";
        config.tools.ffprobe = "/fake/ffprobe";
        config.outputDirectory = fs::temp_directory_path() / "yt2mp3-test-out";
        try {
            yt2mp3::ConversionService service(fake, config);
            service.convert(good, "mp3");
            check(false, "missing downloader should throw on the YouTube path");
        } catch (const yt2mp3::Error& e) {
            check(e.kind() == yt2mp3::ErrorKind::kToolMissing,
                  "missing downloader kind");
        }
        check(fake.calls.empty(), "missing downloader starts zero processes");
        fs::remove_all(config.outputDirectory);
    }

    // --- ffprobe is required: a config without it is rejected up front,
    // and a job never publishes without successful stream verification.
    {
        FakeRunner fake;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::JobConfig config = makeConfig(outDir, /*withProbe=*/false);
        try {
            yt2mp3::ConversionService service(fake, config);
            check(false, "missing ffprobe should throw");
        } catch (const yt2mp3::Error& e) {
            check(e.kind() == yt2mp3::ErrorKind::kToolMissing,
                  "missing ffprobe kind");
            check(std::string(e.what()).find("ffprobe") != std::string::npos,
                  "missing ffprobe message names the tool");
        }
        check(fake.calls.empty(), "missing ffprobe starts zero processes");
        fs::remove_all(outDir);
    }

    // --- Parse once: makeRequest carries the parsed ID and format enum;
    // the service converts the request without re-parsing strings.
    {
        yt2mp3::ConversionRequest request =
            yt2mp3::ConversionService::makeRequest(good, "wav");
        check(request.video.videoId == "EtOWvxs0AtQ", "makeRequest video id");
        check(request.format == yt2mp3::OutputFormat::kWav,
              "makeRequest format enum");
        try {
            yt2mp3::ConversionService::makeRequest(
                "https://www.youtube.com/watch?v=abc", "mp3");
            check(false, "makeRequest accepts a bad id");
        } catch (const yt2mp3::Error& e) {
            check(e.kind() == yt2mp3::ErrorKind::kInvalidInput,
                  "makeRequest rejects bad id");
        }
        try {
            yt2mp3::ConversionService::makeRequest(good, "ogg");
            check(false, "makeRequest accepts a bad format");
        } catch (const yt2mp3::Error& e) {
            check(e.kind() == yt2mp3::ErrorKind::kInvalidInput,
                  "makeRequest rejects bad format");
        }
        // The request overload works end to end and never consults the
        // original strings.
        FakeRunner fake;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        auto result = service.convert(request);
        check(result.format == yt2mp3::OutputFormat::kWav,
              "request overload keeps the enum");
        check(result.outputPath.filename() == "output_EtOWvxs0AtQ.wav",
              "request overload publishes the parsed format");
        fs::remove_all(outDir);
    }

    // --- Diagnostics live inside the workspace, so they are capped and
    // cleaned up with it.
    {
        FakeRunner fake;
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-out";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        service.convert(good, "mp3");
        bool hasDiagnosticsDir = false;
        for (const auto& call : fake.calls) {
            if (!call.request.diagnosticsDirectory.empty()) {
                hasDiagnosticsDir = true;
                check(call.request.diagnosticsDirectory.parent_path() ==
                          fs::path(call.request.workingDirectory),
                      "diagnostics dir is inside the job workspace");
            }
        }
        check(hasDiagnosticsDir, "service passes a diagnostics directory");
        check(fs::exists(outDir / "output_EtOWvxs0AtQ.mp3"),
              "conversion with workspace diagnostics publishes");
        fs::remove_all(outDir);
    }

    // A probe can exceed the cap while running or exit between polls.
    for (auto mode : {FakeRunner::Mode::kProbeOverCapWhileRunning,
                      FakeRunner::Mode::kProbeOverCapOnExit}) {
        FakeRunner fake;
        fake.mode = mode;
        auto outDir = fs::temp_directory_path() / "yt2mp3-test-probe-cap";
        fs::remove_all(outDir);
        auto config = makeConfig(outDir);
        config.maxWorkspaceBytes = 1024;
        yt2mp3::ConversionService service(fake, config);
        try {
            service.convert(good, "mp3");
            check(false, "oversized probe diagnostics prevent publishing");
        } catch (const yt2mp3::Error& e) {
            check(e.kind() == yt2mp3::ErrorKind::kToolFailed &&
                      e.message().find("workspace size limit") !=
                          std::string::npos,
                  "oversized probe diagnostics report the workspace limit");
        }
        check(fake.calls.size() == 3, "workspace cap test reaches the probe");
        check(fake.probeAborted ==
                  (mode == FakeRunner::Mode::kProbeOverCapWhileRunning),
              "running probe is cancelled by the workspace limit");
        check(fs::is_empty(outDir),
              "over-cap probe leaves no output or workspace");
        fs::remove_all(outDir);
    }

    // --- Bounded queue: concurrent limit, waiting room, saturation.
    {
        FakeRunner fake;
        fake.closeGate();  // hold the single worker inside the first job
        fs::path outDir = fs::temp_directory_path() / "yt2mp3-test-queue";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        yt2mp3::JobQueue queue(service, /*maxConcurrent=*/1, /*maxQueue=*/1);
        int startedJobs = 0;
        queue.setStartCallback(
            [&startedJobs](const yt2mp3::ConversionRequest&) {
                ++startedJobs;
            });
        auto firstRequest = yt2mp3::ConversionService::makeRequest(good, "mp3");
        auto secondRequest =
            yt2mp3::ConversionService::makeRequest(good, "wav");
        auto first = queue.submit(firstRequest);
        // Give the worker a moment to pick up job one.
        for (int i = 0; i < 200 && queue.activeCount() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(queue.activeCount() == 1, "one active job");
        auto second = queue.submit(secondRequest);
        check(queue.queuedCount() == 1, "one queued job");
        // Third job is over both limits.
        try {
            queue.submit(firstRequest);
            check(false, "queue should be saturated");
        } catch (const yt2mp3::Error& e) {
            check(e.kind() == yt2mp3::ErrorKind::kBusy,
                  "saturation reports kBusy");
        }
        fake.openGate();
        try {
            first.get();
            second.get();
            check(true, "bounded queue runs submitted jobs");
            check(startedJobs == 2, "start callback runs once per job");
        } catch (const std::exception& e) {
            check(false, std::string("bounded queue job failed: ") + e.what());
        }
        fs::remove_all(outDir);
    }

    // Work submitted before the workers pick up their first jobs already
    // occupies capacity. Hold all admitted work until the burst is over.
    for (std::size_t waitingSlots : {0u, 8u}) {
        FakeRunner fake;
        fake.closeGate();
        auto outDir = fs::temp_directory_path() / "yt2mp3-test-queue-burst";
        fs::remove_all(outDir);
        yt2mp3::ConversionService service(fake, makeConfig(outDir));
        constexpr std::size_t workers = 2;
        const std::size_t capacity = workers + waitingSlots;
        std::vector<std::shared_future<yt2mp3::JobResult>> accepted;
        {
            yt2mp3::JobQueue queue(service, workers, waitingSlots);
            for (std::size_t i = 0; i < 32; ++i) {
                const auto request = yt2mp3::ConversionService::makeRequest(
                    "https://youtu.be/abcdefgh" + std::to_string(100 + i),
                    "mp3");
                try {
                    accepted.push_back(queue.submit(request));
                } catch (const yt2mp3::Error& e) {
                    check(e.kind() == yt2mp3::ErrorKind::kBusy,
                          "burst saturation reports kBusy");
                }
            }
            check(accepted.size() == capacity,
                  "startup burst accepts exactly the configured capacity");
            check(queue.queuedCount() <= waitingSlots,
                  "waiting count excludes jobs reserved for available workers");
            fake.openGate();
            for (auto& job : accepted) {
                check(fs::exists(job.get().outputPath),
                      "admitted job publishes");
            }
        }
        fs::remove_all(outDir);
    }

    // directorySize must not add file_size's error sentinel
    // (uintmax_t(-1)) when a file disappears between is_regular_file and
    // file_size.
    {
        fs::path dir = fs::temp_directory_path() / "yt2mp3-test-dirsize";
        fs::remove_all(dir);
        fs::create_directories(dir);
        writeFile(dir / "a.bin", std::string(10, 'a'));
        writeFile(dir / "b.bin", std::string(20, 'b'));
        fs::create_directories(dir / "sub");
        writeFile(dir / "sub" / "c.bin", std::string(5, 'c'));
        check(yt2mp3::directorySize(dir) == 35,
              "directorySize sums regular files and skips directories");

        fs::path racing = dir / "race.bin";
        writeFile(racing, std::string(1, 'x'));
        std::atomic<bool> stop{false};
        std::thread mutator([&] {
            fs::path alt = dir / "race.bin.tmp";
            while (!stop.load()) {
                std::error_code rec;
                fs::rename(racing, alt, rec);
                fs::rename(alt, racing, rec);
            }
        });
        bool sawSentinel = false;
        std::uintmax_t maxSeen = 0;
        for (int i = 0; i < 8000; ++i) {
            std::uintmax_t size = yt2mp3::directorySize(dir);
            if (size == static_cast<std::uintmax_t>(-1) || size > 1000000)
                sawSentinel = true;
            if (size > maxSeen)
                maxSeen = size;
        }
        stop.store(true);
        mutator.join();
        check(!sawSentinel,
              "directorySize skips disappearing files instead of adding "
              "uintmax_t(-1)");
        check(maxSeen < 1000, "directorySize stays small during a rename race");
        fs::remove_all(dir);
    }
}

}  // namespace

int main() {
    run();
    std::cout << "service: " << checks << " checks, " << failures
              << " failures\n";
    return failures == 0 ? 0 : 1;
}
