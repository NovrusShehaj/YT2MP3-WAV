// Real offline FFmpeg integration tests. These need ffmpeg/ffprobe on
// PATH and a generated fixture; CMake registers this test only when both
// tools are present. No network: the input is a local file.
//
// Checks: container, streams, codec, duration tolerance and audio
// properties for mp3, wav and mp4, plus the negative case (a silent
// video with no audio track must fail audio extraction).
#include "yt2mp3_core.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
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

// Run ffprobe and return its output (combined).
std::string probe(const std::string& ffprobe, const fs::path& file,
                  const std::string& entries) {
    yt2mp3::PosixProcessRunner runner;
    yt2mp3::ProcessRequest req;
    req.argv = {ffprobe, "-v",  "error",        "-show_entries",
                entries, "-of", "default=nw=1", file.string()};
    req.timeoutMs = 30000;
    auto result = runner.run(req);
    return result.stdoutCaptured;
}

bool contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

// Parse a "key=value" line from ffprobe's default=nw=1 output.
std::string valueOf(const std::string& text, const std::string& key) {
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::string prefix = key + "=";
        if (line.rfind(prefix, 0) == 0)
            return line.substr(prefix.size());
    }
    return {};
}

std::string fixtureDir() {
    const char* env = std::getenv("YT2MP3_FIXTURE_DIR");
    if (env != nullptr && *env != '\0')
        return env;
    return (fs::temp_directory_path() / "yt2mp3-fixture").string();
}

// Hash one mapped stream's packets without re-encoding, so stream-copy can
// be distinguished from a re-encode that merely has the same codec name.
std::string streamHash(const std::string& ffmpeg, const fs::path& file,
                       const std::string& streamSpec) {
    yt2mp3::PosixProcessRunner runner;
    yt2mp3::ProcessRequest req;
    req.argv = {ffmpeg,     "-v", "error", "-i", file.string(), "-map",
                streamSpec, "-c", "copy",  "-f", "md5",         "-"};
    req.timeoutMs = 30000;
    auto result = runner.run(req);
    return result.exitCode == 0 ? result.stdoutCaptured : std::string();
}

void run() {
    yt2mp3::ToolPaths tools = yt2mp3::resolveToolPaths();
    if (tools.ffmpeg.empty() || tools.ffprobe.empty()) {
        std::cout << "integration: ffmpeg/ffprobe not found; skipping\n";
        return;
    }
    const fs::path fixture = fixtureDir();
    const fs::path sample = fixture / "sample.mp4";
    const fs::path silent = fixture / "silent.mp4";
    if (!fs::exists(sample) || !fs::exists(silent)) {
        std::cout << "integration: fixture missing in " << fixture
                  << "; run tests/generate_fixture.sh first\n";
        failures += 1;
        return;
    }

    const std::string sourceVideoHash =
        streamHash(tools.ffmpeg, sample, "0:v:0");
    const std::string sourceAudioHash =
        streamHash(tools.ffmpeg, sample, "0:a:0");
    check(!sourceVideoHash.empty(), "source video stream hash computed");
    check(!sourceAudioHash.empty(), "source audio stream hash computed");

    const fs::path outDir = fs::temp_directory_path() / "yt2mp3-int-out";
    fs::remove_all(outDir);

    yt2mp3::JobConfig config;
    config.tools = tools;
    config.outputDirectory = outDir;
    yt2mp3::PosixProcessRunner runner;
    yt2mp3::ConversionService service(runner, config);

    // --- MP3: mp3 container, audio only, 44.1 kHz, stereo, ~192 kb/s.
    {
        auto request =
            yt2mp3::ConversionService::makeLocalFileRequest(sample, "mp3");
        auto result = service.convert(request);
        check(result.mimeType == "audio/mpeg", "mp3 mime type");
        std::string info =
            probe(tools.ffprobe, result.outputPath,
                  "stream=codec_type,codec_name,sample_rate,"
                  "channels,bit_rate:format=format_name,duration");
        check(contains(info, "format_name=mp3"), "mp3 container");
        check(contains(info, "codec_name=mp3"), "mp3 codec");
        check(contains(info, "sample_rate=44100"), "mp3 44.1 kHz");
        check(contains(info, "channels=2"), "mp3 stereo");
        check(contains(info, "bit_rate=192000") ||
                  contains(info, "bit_rate=1920"),
              "mp3 ~192 kb/s");
        double duration = std::atof(valueOf(info, "duration").c_str());
        check(duration > 2.5 && duration < 3.5, "mp3 duration ~3s");
        check(!contains(info, "codec_type=video"), "mp3 has no video stream");
    }

    // --- WAV: 16-bit PCM, 44.1 kHz, stereo.
    {
        auto request =
            yt2mp3::ConversionService::makeLocalFileRequest(sample, "wav");
        auto result = service.convert(request);
        check(result.mimeType == "audio/wav", "wav mime type");
        std::string info = probe(tools.ffprobe, result.outputPath,
                                 "stream=codec_type,codec_name,sample_rate,"
                                 "channels:format=format_name,duration");
        check(contains(info, "format_name=wav"), "wav container");
        check(contains(info, "codec_name=pcm_s16le"), "wav PCM 16-bit");
        check(contains(info, "sample_rate=44100"), "wav 44.1 kHz");
        check(contains(info, "channels=2"), "wav stereo");
        double duration = std::atof(valueOf(info, "duration").c_str());
        check(duration > 2.5 && duration < 3.5, "wav duration ~3s");
    }

    // --- MP4: video + audio tracks, both present.
    {
        auto request =
            yt2mp3::ConversionService::makeLocalFileRequest(sample, "mp4");
        auto result = service.convert(request);
        check(result.mimeType == "video/mp4", "mp4 mime type");
        std::string info = probe(tools.ffprobe, result.outputPath,
                                 "stream=codec_type,codec_name:format="
                                 "format_name,duration");
        check(contains(info, "codec_type=video"), "mp4 has video");
        check(contains(info, "codec_type=audio"), "mp4 has audio");
        check(contains(info, "codec_name=h264"), "mp4 video codec is H.264");
        check(contains(info, "codec_name=aac"), "mp4 audio codec is AAC");
        check(contains(info, "format_name=mov,mp4"), "mp4 container");
        double duration = std::atof(valueOf(info, "duration").c_str());
        check(duration > 2.5 && duration < 3.5, "mp4 duration ~3s");
        check(streamHash(tools.ffmpeg, result.outputPath, "0:v:0") ==
                  sourceVideoHash,
              "mp4 compatible video stream is copied unchanged");
        check(streamHash(tools.ffmpeg, result.outputPath, "0:a:0") ==
                  sourceAudioHash,
              "mp4 compatible AAC audio stream is copied unchanged");
    }

    // --- Negative case: a silent video with no audio track must fail
    // audio extraction (and publish nothing).
    {
        auto request =
            yt2mp3::ConversionService::makeLocalFileRequest(silent, "mp3");
        bool threw = false;
        std::string message;
        try {
            service.convert(request);
        } catch (const yt2mp3::Error& e) {
            threw = true;
            message = e.what();
        }
        check(threw, "silent video fails audio extraction");
        check(message.find("audio") != std::string::npos ||
                  message.find("stream") != std::string::npos,
              "silent failure names the missing audio stream: " + message);
        check(!fs::exists(outDir / "output_silent.mp3"),
              "silent video publishes nothing");
    }

    fs::remove_all(outDir);
}

}  // namespace

int main() {
    run();
    std::cout << "integration: " << checks << " checks, " << failures
              << " failures\n";
    return failures == 0 ? 0 : 1;
}
