// CLI entry point. Thin: parse flags, resolve tools, delegate to the
// core service, print the result. Never starts a listener.
#include "yt2mp3_core.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

void printUsage(std::ostream& out) {
    out << "Usage: yt2mp3 [options] <url>\n"
           "       yt2mp3 --input <file> [options]\n"
           "\n"
           "Convert a YouTube video, or a local media file, to mp3, mp4, or "
           "wav.\n"
           "\n"
           "Options:\n"
           "  --url <url>        YouTube watch or youtu.be URL (or pass as "
           "positional)\n"
           "  --input <file>     Local input file (offline; no download)\n"
           "  --format <fmt>     Output format: mp3, mp4, or wav (default: "
           "mp3)\n"
           "  --output-dir <d>  Directory for the published file\n"
           "                       (default: current directory)\n"
           "  --help            Show this help and exit\n"
           "  --version          Show the version and exit\n"
           "\n"
           "Exit codes: 0 ok, 1 failure, 2 invalid input, 3 tool missing,\n"
           "            4 destination exists, 5 timeout.\n";
}

bool hasFlag(int argc, char** argv, const char* flag) {
    for (int i = 1; i < argc; ++i) {
        if (flag == std::string(argv[i]))
            return true;
    }
    return false;
}

std::string optionValue(int argc, char** argv, const char* flag, bool* found) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (flag == std::string(argv[i])) {
            *found = true;
            return argv[i + 1];
        }
    }
    *found = false;
    return {};
}

int exitCodeFor(yt2mp3::ErrorKind kind) {
    switch (kind) {
        case yt2mp3::ErrorKind::kInvalidInput:
            return 2;
        case yt2mp3::ErrorKind::kToolMissing:
            return 3;
        case yt2mp3::ErrorKind::kOutputExists:
            return 4;
        case yt2mp3::ErrorKind::kToolTimedOut:
            return 5;
        default:
            return 1;
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (hasFlag(argc, argv, "--help") || hasFlag(argc, argv, "-h")) {
        printUsage(std::cout);
        return 0;
    }
    if (hasFlag(argc, argv, "--version")) {
        std::cout << "yt2mp3 0.1.0\n";
        return 0;
    }

    bool found = false;
    std::string input = optionValue(argc, argv, "--input", &found);
    std::string url = optionValue(argc, argv, "--url", &found);
    std::string format = optionValue(argc, argv, "--format", &found);
    if (format.empty())
        format = "mp3";
    std::string outputDir = optionValue(argc, argv, "--output-dir", &found);
    if (outputDir.empty())
        outputDir = ".";

    if (input.empty() && url.empty()) {
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (!arg.empty() && arg[0] != '-') {
                url = arg;
                break;
            }
        }
    }
    const bool isLocalInput = !input.empty();
    if (!isLocalInput && url.empty()) {
        std::cerr << "Error: a YouTube URL (positional or --url) or --input "
                     "<file> is required\n";
        printUsage(std::cerr);
        return 2;
    }
    if (isLocalInput && !url.empty()) {
        std::cerr << "Error: use either --input or a URL, not both\n";
        return 2;
    }

    // Validate input once, before checking tools, so a bad URL reports as
    // a bad URL even on a machine with no media tools installed. The
    // parsed request (ID + format enum, or local path + enum) is what the
    // service receives; the strings are never parsed a second time.
    yt2mp3::ConversionRequest request;
    try {
        if (isLocalInput) {
            request =
                yt2mp3::ConversionService::makeLocalFileRequest(input, format);
        } else {
            request = yt2mp3::ConversionService::makeRequest(url, format);
        }
    } catch (const yt2mp3::Error& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return exitCodeFor(e.kind());
    }

    yt2mp3::ToolPaths tools = yt2mp3::resolveToolPaths();
    // A local input needs no downloader; a URL does.
    if (!isLocalInput && tools.downloader.empty()) {
        std::cerr << "Error: no downloader found on PATH "
                     "(looked for yt-dlp, then youtube-dl)\n";
        return 3;
    }
    if (tools.ffmpeg.empty()) {
        std::cerr << "Error: ffmpeg not found on PATH\n";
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
    config.outputDirectory = std::filesystem::path(outputDir);

    try {
        yt2mp3::ConversionService service(runner, config);
        yt2mp3::JobResult result = service.convert(request);
        std::cout << "Saved " << result.mimeType << " file as "
                  << result.outputPath.string() << "\n";
        return 0;
    } catch (const yt2mp3::Error& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return exitCodeFor(e.kind());
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
