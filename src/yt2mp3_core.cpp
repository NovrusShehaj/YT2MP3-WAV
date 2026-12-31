#include "yt2mp3_core.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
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
    if (id.size() != 11)
        return false;
    return std::all_of(id.begin(), id.end(), isVideoIdChar);
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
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
        std::string piece = query.substr(
            start, amp == std::string::npos ? std::string::npos : amp - start);
        if (!piece.empty()) {
            std::size_t eq = piece.find('=');
            if (eq == std::string::npos) {
                out.push_back({piece, "", false});
            } else {
                out.push_back(
                    {piece.substr(0, eq), piece.substr(eq + 1), true});
            }
        }
        if (amp == std::string::npos)
            break;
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
    if (format == "mp3")
        return OutputFormat::kMp3;
    if (format == "mp4")
        return OutputFormat::kMp4;
    if (format == "wav")
        return OutputFormat::kWav;
    throw Error(ErrorKind::kInvalidInput, "unsupported format: '" + format +
                                              "' (expected mp3, mp4, or wav)");
}

const char* formatExtension(OutputFormat format) {
    switch (format) {
        case OutputFormat::kMp3:
            return "mp3";
        case OutputFormat::kMp4:
            return "mp4";
        case OutputFormat::kWav:
            return "wav";
    }
    return "";
}

const char* formatMimeType(OutputFormat format) {
    switch (format) {
        case OutputFormat::kMp3:
            return "audio/mpeg";
        case OutputFormat::kMp4:
            return "video/mp4";
        case OutputFormat::kWav:
            return "audio/wav";
    }
    return "application/octet-stream";
}

// ---------------------------------------------------------------------------
// URL parsing
// ---------------------------------------------------------------------------

ParsedVideo parseYouTubeUrl(const std::string& url) {
    if (url.empty())
        invalidUrl("empty");
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f || c == '\\') {
            invalidUrl("contains whitespace, control character, or backslash");
        }
    }

    std::size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos)
        invalidUrl("missing scheme");
    if (url.substr(0, schemeEnd) != "https") {
        invalidUrl("only https URLs are accepted");
    }

    std::string rest = url.substr(schemeEnd + 3);
    // Discard any fragment: it never identifies a video.
    std::size_t hash = rest.find('#');
    if (hash != std::string::npos)
        rest.erase(hash);

    // Authority ends at the first '/', '?' or end of string.
    std::size_t authEnd = rest.find_first_of("/?");
    std::string authority =
        authEnd == std::string::npos ? rest : rest.substr(0, authEnd);
    if (authority.empty())
        invalidUrl("missing host");
    if (authority.find('@') != std::string::npos) {
        invalidUrl("credentials in URL are not allowed");
    }
    if (authority.find(':') != std::string::npos) {
        invalidUrl("ports are not allowed");
    }
    std::string host = toLower(authority);
    const bool isWatchHost = host == "youtube.com" || host == "www.youtube.com";
    const bool isShortHost = host == "youtu.be";
    if (!isWatchHost && !isShortHost)
        invalidUrl("unrecognized host '" + host + "'");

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
            invalidUrl(
                "youtu.be ID must be exactly 11 characters of "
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
        if (path != "/watch")
            invalidUrl("only /watch paths are accepted");
        if (!hasQuery)
            invalidUrl("/watch link is missing a v parameter");
        int vCount = 0;
        std::string vValue;
        for (const auto& param : splitQuery(query)) {
            if (param.name == "v") {
                ++vCount;
                vValue = param.value;
            }
        }
        if (vCount != 1)
            invalidUrl("exactly one v parameter is required");
        if (vValue.find('%') != std::string::npos) {
            invalidUrl("v parameter must be an unencoded 11-character ID");
        }
        if (!isValidVideoId(vValue)) {
            invalidUrl(
                "v parameter must be exactly 11 characters of "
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
    if (pathEnv == nullptr || *pathEnv == '\0')
        return {};
    std::string pathEnvStr(pathEnv);
    std::size_t start = 0;
    while (start <= pathEnvStr.size()) {
        std::size_t colon = pathEnvStr.find(':', start);
        std::string dir = pathEnvStr.substr(start, colon == std::string::npos
                                                       ? std::string::npos
                                                       : colon - start);
        if (dir.empty())
            dir = ".";
        std::filesystem::path candidate = std::filesystem::path(dir) / name;
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
#if defined(__unix__) || defined(__APPLE__)
            if (::access(candidate.c_str(), X_OK) != 0) {
                if (colon == std::string::npos)
                    break;
                start = colon + 1;
                continue;
            }
#endif
            // Child processes chdir into a private workspace, so a
            // relative PATH entry would be unusable at spawn time.
            std::error_code absEc;
            std::filesystem::path absolute =
                std::filesystem::absolute(candidate, absEc);
            return absEc ? candidate : absolute;
        }
        if (colon == std::string::npos)
            break;
        start = colon + 1;
    }
    return {};
}

ToolPaths resolveToolPaths() {
    ToolPaths tools;
    auto downloader = findOnPath("yt-dlp");
    if (downloader.empty())
        downloader = findOnPath("youtube-dl");
    if (!downloader.empty())
        tools.downloader = downloader.string();
    auto ffmpeg = findOnPath("ffmpeg");
    if (!ffmpeg.empty())
        tools.ffmpeg = ffmpeg.string();
    auto ffprobe = findOnPath("ffprobe");
    if (!ffprobe.empty())
        tools.ffprobe = ffprobe.string();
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
    unsigned long long n = seed ^ tick ^ (++counter * 0x9E3779B97F4A7C15ULL);
    const char* hex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 16; ++i)
        out += hex[(n >> (i * 4)) & 0xf];
    return out;
}

class JobWorkspace {
public:
    explicit JobWorkspace(std::filesystem::path destinationRoot) {
        if (destinationRoot.empty()) {
            throw Error(ErrorKind::kInternal,
                        "destination directory is not set");
        }
        for (int attempt = 0; attempt < 100; ++attempt) {
            path_ = destinationRoot / (".yt2mp3-job-" + randomSuffix());
            std::error_code createEc;
            if (std::filesystem::create_directory(path_, createEc)) {
                created_ = true;
                break;
            }
            if (attempt == 99) {
                throw Error(ErrorKind::kInternal,
                            "could not create a unique job workspace");
            }
        }
        chmodPrivate();
    }

    JobWorkspace(const JobWorkspace&) = delete;
    JobWorkspace& operator=(const JobWorkspace&) = delete;

    ~JobWorkspace() {
        if (!created_)
            return;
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

}  // namespace

std::uintmax_t directorySize(const std::filesystem::path& dir) {
    std::error_code ec;
    std::uintmax_t total = 0;
    for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        std::error_code fileEc;
        if (!it->is_regular_file(fileEc) || fileEc)
            continue;
        const std::uintmax_t size =
            std::filesystem::file_size(it->path(), fileEc);
        if (fileEc)
            continue;
        total += size;
    }
    return total;
}

namespace {

std::string firstDiagnostic(const std::string& text, std::size_t limit) {
    std::string tail =
        text.substr(text.size() > limit ? text.size() - limit : 0);
    // Keep the last line: exit diagnostics are usually at the end.
    std::size_t newline = tail.rfind('\n');
    if (newline != std::string::npos) {
        std::string last = tail.substr(newline + 1);
        if (!last.empty())
            return last;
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
        return Error(
            ErrorKind::kToolTimedOut,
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
// ---------------------------------------------------------------------------
// Downloader adapter for yt-dlp / youtube-dl. The two tools share the
// flags used here. Adapter flags are exercised against yt-dlp 2024.04.09
// and youtube-dl 2021.12.17 by tests/downloader_compat_smoke.sh. Live
// YouTube checks are opt-in (tests/live_downloader_smoke.sh).
// ---------------------------------------------------------------------------
class YtDlpAdapter : public DownloaderAdapter {
public:
    explicit YtDlpAdapter(std::string path)
        : path_(std::move(path)),
          name_(std::filesystem::path(path_).filename().string()) {
        if (name_.empty())
            name_ = "downloader";
    }

    const char* name() const override { return name_.c_str(); }

    std::vector<std::string> buildArgs(
        const std::string& canonicalUrl,
        const std::filesystem::path& outputTemplate,
        OutputFormat format) const override {
        std::vector<std::string> argv = {
            path_,           "--no-playlist",   "--no-progress",
            "--no-warnings", "--retries",       "3",
            "--no-color",    "--no-overwrites", "--no-part"};
        if (format != OutputFormat::kMp4) {
            // Audio-only input for MP3/WAV: ask for the audio stream and
            // let the tool hand back a wav, then ffmpeg builds the final
            // profile from that. Avoids downloading video for audio output.
            argv.push_back("--extract-audio");
            argv.push_back("--audio-format");
            argv.push_back("wav");
            argv.push_back("--audio-quality");
            argv.push_back("0");
        } else {
            argv.push_back("-f");
            argv.push_back(
                "bestvideo[ext=mp4]+bestaudio[ext=m4a]/best[ext=mp4]/best");
        }
        argv.push_back("-o");
        argv.push_back(outputTemplate.string());
        argv.push_back(canonicalUrl);
        return argv;
    }

    std::filesystem::path locateOutput(
        const std::filesystem::path& workspace) const override {
        // The template is "input.%(ext)s"; the downloader decides the
        // extension (e.g. input.wav for --extract-audio). Find the
        // largest regular file starting with "input." in the workspace.
        std::filesystem::path best;
        std::uintmax_t bestSize = 0;
        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator(workspace, ec);
             !ec && it != std::filesystem::directory_iterator();
             it.increment(ec)) {
            std::error_code fec;
            if (!it->is_regular_file(fec) || fec)
                continue;
            const std::string name = it->path().filename().string();
            if (name.rfind("input.", 0) != 0)
                continue;
            std::uintmax_t size = std::filesystem::file_size(it->path(), fec);
            if (fec)
                size = 0;
            if (best.empty() || size > bestSize) {
                best = it->path();
                bestSize = size;
            }
        }
        return best;
    }

private:
    std::string path_;
    std::string name_;
};

// Build the conversion command for a profile. MP4 has two variants: a
// stream-copy attempt (both compatible tracks copied unchanged) and a
// documented re-encode fallback.
std::vector<std::string> convertArgvFor(const std::string& ffmpeg,
                                        OutputFormat format,
                                        const std::filesystem::path& inputPath,
                                        const std::filesystem::path& stagedPath,
                                        bool mp4Fallback) {
    const OutputProfile& profile = profileFor(format);
    std::vector<std::string> argv = {ffmpeg, "-nostdin", "-y", "-i",
                                     inputPath.string()};
    if (format == OutputFormat::kMp3) {
        argv.insert(argv.end(),
                    {"-vn", "-ar", std::to_string(profile.sampleRate), "-ac",
                     std::to_string(profile.channels), "-b:a",
                     std::to_string(profile.audioBitrateKbps) + "k", "-codec:a",
                     "libmp3lame"});
    } else if (format == OutputFormat::kWav) {
        argv.insert(
            argv.end(),
            {"-vn", "-ar", std::to_string(profile.sampleRate), "-ac",
             std::to_string(profile.channels), "-codec:a", "pcm_s16le"});
    } else if (format == OutputFormat::kMp4) {
        if (mp4Fallback) {
            // Documented fallback: re-encode incompatible video to H.264
            // and audio to AAC so the MP4 always has a valid video+audio
            // pair.
            argv.insert(argv.end(),
                        {"-c:v", "libx264", "-preset", "veryfast", "-crf", "23",
                         "-c:a", "aac", "-b:a", "192k"});
        } else {
            // Preferred path: stream-copy both tracks unchanged. The
            // staged file is probed below; if the result is not
            // H.264+AAC the fallback re-encodes it.
            argv.insert(argv.end(), {"-c:v", "copy", "-c:a", "copy"});
        }
    }
    argv.push_back(stagedPath.string());
    return argv;
}

std::vector<std::string> probeArgv(const std::string& ffprobe,
                                   const std::filesystem::path& file) {
    return {ffprobe,
            "-v",
            "error",
            "-show_entries",
            "stream=codec_type,codec_name",
            "-of",
            "csv=p=0",
            file.string()};
}

struct StreamSummary {
    bool hasAudio = false;
    bool hasVideo = false;
    std::string audioCodec;
    std::string videoCodec;
};

StreamSummary summarizeStreams(const std::string& probeOutput) {
    StreamSummary summary;
    std::size_t start = 0;
    while (start <= probeOutput.size()) {
        std::size_t nl = probeOutput.find('\n', start);
        std::string line = probeOutput.substr(
            start, nl == std::string::npos ? std::string::npos : nl - start);
        // ffprobe csv=p=0 prints one line per stream containing the
        // codec_name and codec_type fields. ffprobe emits them in its own
        // field order (codec_name first in practice), so identify the type
        // by value instead of relying on column order.
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        std::string type;
        std::string codec;
        std::size_t fieldStart = 0;
        while (fieldStart <= line.size()) {
            const std::size_t comma = line.find(',', fieldStart);
            const std::string field = line.substr(
                fieldStart, comma == std::string::npos ? std::string::npos
                                                       : comma - fieldStart);
            if (field == "audio" || field == "video" || field == "subtitle" ||
                field == "data" || field == "attachment") {
                type = field;
            } else if (!field.empty()) {
                codec = field;
            }
            if (comma == std::string::npos)
                break;
            fieldStart = comma + 1;
        }
        if (type == "audio") {
            summary.hasAudio = true;
            summary.audioCodec = codec;
        }
        if (type == "video") {
            summary.hasVideo = true;
            summary.videoCodec = codec;
        }
        if (nl == std::string::npos)
            break;
        start = nl + 1;
    }
    return summary;
}

bool streamsMatchProfile(const StreamSummary& summary, OutputFormat format) {
    const OutputProfile& profile = profileFor(format);
    if (format == OutputFormat::kMp3 || format == OutputFormat::kWav) {
        return summary.hasAudio && !summary.hasVideo &&
               summary.audioCodec == profile.audioCodec;
    }
    if (format == OutputFormat::kMp4) {
        return summary.hasAudio && summary.hasVideo &&
               summary.audioCodec == profile.audioCodec &&
               summary.videoCodec == profile.videoCodec;
    }
    return false;
}

// Explicit missing-stream report: names what the staged file lacks.
std::string missingStreamsMessage(const std::string& probeOutput,
                                  OutputFormat format) {
    StreamSummary summary = summarizeStreams(probeOutput);
    std::string missing;
    if (format == OutputFormat::kMp3 || format == OutputFormat::kWav) {
        if (!summary.hasAudio)
            missing = "audio stream";
        if (summary.hasVideo) {
            missing += (missing.empty() ? "" : " and ");
            missing += "video stream present in an audio-only output";
        }
    } else {
        if (!summary.hasAudio)
            missing = "audio stream";
        if (!summary.hasVideo) {
            missing += (missing.empty() ? "" : " and ");
            missing += "video stream";
        }
    }
    if (missing.empty())
        missing = "required streams";
    return "converted file is missing required streams for " +
           std::string(formatExtension(format)) + ": missing " + missing;
}

// Verification failure text: missing streams are named explicitly, and a
// present-but-incompatible codec is reported with expected/actual values.
std::string verificationMessage(const std::string& probeOutput,
                                OutputFormat format) {
    const StreamSummary summary = summarizeStreams(probeOutput);
    const OutputProfile& profile = profileFor(format);
    if ((format == OutputFormat::kMp3 || format == OutputFormat::kWav) &&
        (!summary.hasAudio || summary.hasVideo)) {
        return missingStreamsMessage(probeOutput, format);
    }
    if (format == OutputFormat::kMp4 &&
        (!summary.hasAudio || !summary.hasVideo)) {
        return missingStreamsMessage(probeOutput, format);
    }
    return "converted file has incompatible codecs for " +
           std::string(formatExtension(format)) +
           ": expected audio=" + profile.audioCodec +
           (format == OutputFormat::kMp4
                ? std::string(", video=") + profile.videoCodec
                : std::string()) +
           ", got audio=" +
           (summary.audioCodec.empty() ? "(missing)" : summary.audioCodec) +
           (format == OutputFormat::kMp4
                ? ", video=" + (summary.videoCodec.empty() ? "(missing)"
                                                           : summary.videoCodec)
                : std::string());
}

}  // namespace

// ---------------------------------------------------------------------------
// Public helpers that wrap the anonymous-namespace implementations.
// ---------------------------------------------------------------------------

const OutputProfile& profileFor(OutputFormat format) {
    static const OutputProfile kMp3{
        OutputFormat::kMp3, "mp3", "mp3", 44100, 2, 192, nullptr, nullptr};
    static const OutputProfile kWav{
        OutputFormat::kWav, "wav", "pcm_s16le", 44100, 2, 0, nullptr, nullptr};
    static const OutputProfile kMp4{
        OutputFormat::kMp4, "mp4", "aac", 0, 0, 192, "h264", "h264"};
    switch (format) {
        case OutputFormat::kMp3:
            return kMp3;
        case OutputFormat::kWav:
            return kWav;
        case OutputFormat::kMp4:
            return kMp4;
    }
    return kMp3;
}

std::unique_ptr<DownloaderAdapter> makeDownloaderAdapter(
    const std::string& downloaderPath) {
    return std::make_unique<YtDlpAdapter>(downloaderPath);
}

// ---------------------------------------------------------------------------
// ConversionService
// ---------------------------------------------------------------------------

ConversionService::ConversionService(ProcessRunner& runner, JobConfig config)
    : runner_(runner), config_(std::move(config)) {
    // A downloader is required only for YouTube requests; it is checked
    // on that path (see below), so a local-file-only run needs no
    // downloader installed.
    if (config_.tools.ffmpeg.empty()) {
        throw Error(ErrorKind::kToolMissing, "ffmpeg not found on PATH");
    }
    // Stream verification is mandatory, so ffprobe is required too.
    if (config_.tools.ffprobe.empty()) {
        throw Error(
            ErrorKind::kToolMissing,
            "ffprobe not found on PATH (required for stream verification)");
    }
    if (config_.outputDirectory.empty()) {
        throw Error(ErrorKind::kInvalidInput, "output directory is not set");
    }
    std::error_code ec;
    std::filesystem::create_directories(config_.outputDirectory, ec);
    if (ec || !std::filesystem::is_directory(config_.outputDirectory)) {
        throw Error(ErrorKind::kInternal, "cannot create output directory: " +
                                              config_.outputDirectory.string());
    }
    // Canonicalize to an absolute path. Child processes chdir into the
    // job workspace, so relative argv paths (e.g. "out/.yt2mp3-job-..")
    // would resolve against the wrong base directory.
    std::error_code canonEc;
    std::filesystem::path absolute =
        std::filesystem::canonical(config_.outputDirectory, canonEc);
    if (!canonEc)
        config_.outputDirectory = absolute;
}

ConversionRequest ConversionService::makeRequest(const std::string& url,
                                                 const std::string& format) {
    ConversionRequest request;
    request.source = SourceKind::kYouTube;
    request.video = parseYouTubeUrl(url);
    request.format = parseFormat(format);
    return request;
}

ConversionRequest ConversionService::makeLocalFileRequest(
    const std::filesystem::path& input, const std::string& format) {
    std::error_code ec;
    std::filesystem::path absolute = std::filesystem::absolute(input, ec);
    if (ec)
        absolute = input;
    absolute = std::filesystem::weakly_canonical(absolute, ec);
    if (ec || !std::filesystem::exists(absolute, ec) ||
        !std::filesystem::is_regular_file(absolute, ec)) {
        throw Error(
            ErrorKind::kInvalidInput,
            "local input file does not exist or is not a regular file: " +
                input.string());
    }
    ConversionRequest request;
    request.source = SourceKind::kLocalFile;
    request.localInput = absolute;
    request.format = parseFormat(format);
    return request;
}

JobResult ConversionService::convert(const std::string& url,
                                     const std::string& format) {
    return convert(makeRequest(url, format));
}

JobResult ConversionService::convert(const ParsedVideo& video,
                                     OutputFormat format) {
    ConversionRequest request;
    request.source = SourceKind::kYouTube;
    request.video = video;
    request.format = format;
    return convert(request);
}

JobResult ConversionService::convert(const ConversionRequest& request) {
    // No string parsing here: the request was validated once at the
    // boundary and carries the parsed ID and format enum.
    const OutputFormat format = request.format;
    const bool isLocal = request.source == SourceKind::kLocalFile;

    // The workspace lives inside the destination directory so publish is
    // always a same-filesystem operation.
    JobWorkspace workspace(config_.outputDirectory);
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

    // Resolve the input. A local file is copied into the workspace (so the
    // user's file is never moved or modified); a YouTube URL goes through
    // the downloader adapter, which reports the actual path it produced.
    std::filesystem::path inputPath;
    if (isLocal) {
        inputPath = workspace.path() / ("input." + std::string("src"));
        std::error_code copyEc;
        std::filesystem::copy_file(
            request.localInput, inputPath,
            std::filesystem::copy_options::overwrite_existing, copyEc);
        if (copyEc) {
            throw Error(ErrorKind::kInternal,
                        "could not copy local input into the workspace: " +
                            copyEc.message());
        }
    } else {
        if (config_.tools.downloader.empty() && !config_.downloader) {
            throw Error(ErrorKind::kToolMissing,
                        "no downloader found on PATH (looked for yt-dlp, then "
                        "youtube-dl)");
        }
        const std::shared_ptr<DownloaderAdapter> adapter =
            config_.downloader
                ? config_.downloader
                : std::shared_ptr<DownloaderAdapter>(
                      makeDownloaderAdapter(config_.tools.downloader));
        const std::filesystem::path templatePath =
            workspace.path() / "input.%(ext)s";
        ProcessRequest downloadReq;
        downloadReq.argv = adapter->buildArgs(request.video.canonicalUrl,
                                              templatePath, format);
        downloadReq.timeoutMs = config_.downloadTimeoutMs;
        downloadReq.workingDirectory = workspace.path().string();
        downloadReq.diagnosticsDirectory = diagnosticsDir;
        downloadReq.onProgress = workspaceWithinCap;
        ProcessResult download = runner_.run(downloadReq);
        if (download.aborted) {
            throw capExceeded();
        }
        if (download.spawnFailed || download.timedOut ||
            download.exitCode != 0) {
            throw fromProcessResult(download, "download", adapter->name());
        }
        inputPath = adapter->locateOutput(workspace.path());
        if (inputPath.empty() || !std::filesystem::is_regular_file(inputPath)) {
            throw Error(ErrorKind::kToolFailed,
                        "download finished but produced no input file");
        }
        if (!workspaceWithinCap()) {
            throw capExceeded();
        }
    }

    // Run the conversion for the profile. MP4 tries a full stream copy
    // first (compatible tracks stay byte-for-byte unchanged) and falls
    // back to the documented re-encode when the copy fails or the probed
    // result does not match the profile.
    auto runConvert = [&](bool mp4Fallback) -> ProcessResult {
        ProcessRequest convertReq;
        convertReq.argv = convertArgvFor(config_.tools.ffmpeg, format,
                                         inputPath, stagedPath, mp4Fallback);
        convertReq.timeoutMs = config_.convertTimeoutMs;
        convertReq.workingDirectory = workspace.path().string();
        convertReq.diagnosticsDirectory = diagnosticsDir;
        convertReq.onProgress = workspaceWithinCap;
        return runner_.run(convertReq);
    };
    auto runProbe = [&]() -> ProcessResult {
        ProcessRequest probeReq;
        probeReq.argv = probeArgv(config_.tools.ffprobe, stagedPath);
        probeReq.timeoutMs = 30000;
        probeReq.workingDirectory = workspace.path().string();
        probeReq.diagnosticsDirectory = diagnosticsDir;
        probeReq.onProgress = workspaceWithinCap;
        return runner_.run(probeReq);
    };
    auto checkConversion = [&](const ProcessResult& conversion) {
        if (conversion.aborted)
            throw capExceeded();
        if (conversion.spawnFailed || conversion.timedOut ||
            conversion.exitCode != 0) {
            throw fromProcessResult(conversion, "convert",
                                    config_.tools.ffmpeg);
        }
        if (!std::filesystem::is_regular_file(stagedPath)) {
            throw Error(ErrorKind::kToolFailed,
                        "conversion finished but produced no output file");
        }
        if (!workspaceWithinCap())
            throw capExceeded();
    };
    auto checkProbe = [&](const ProcessResult& probe) {
        if (probe.aborted || !workspaceWithinCap())
            throw capExceeded();
        if (probe.spawnFailed || probe.timedOut || probe.exitCode != 0) {
            throw fromProcessResult(probe, "probe", config_.tools.ffprobe);
        }
    };

    ProcessResult conversion = runConvert(false);
    if (conversion.aborted) {
        throw capExceeded();
    }
    bool usedFallback = false;
    if (format == OutputFormat::kMp4 && !conversion.spawnFailed &&
        !conversion.timedOut && conversion.exitCode != 0) {
        // Copy attempt failed (incompatible codecs): use the fallback.
        conversion = runConvert(true);
        usedFallback = true;
    }
    checkConversion(conversion);

    // Verify the staged file before it can be published. Verification is
    // mandatory: the constructor already rejected a missing ffprobe, and
    // a probe error, missing stream or wrong codec is fatal. For MP4, a
    // copy attempt whose output does not match H.264+AAC gets one re-encode
    // fallback and is probed again.
    if (config_.tools.ffprobe.empty()) {
        throw Error(
            ErrorKind::kToolMissing,
            "ffprobe not found on PATH (required for stream verification)");
    }
    ProcessResult probe = runProbe();
    checkProbe(probe);
    if (format == OutputFormat::kMp4 && !usedFallback &&
        !streamsMatchProfile(summarizeStreams(probe.stdoutCaptured), format)) {
        conversion = runConvert(true);
        checkConversion(conversion);
        probe = runProbe();
        checkProbe(probe);
    }
    if (!streamsMatchProfile(summarizeStreams(probe.stdoutCaptured), format)) {
        throw Error(ErrorKind::kToolFailed,
                    verificationMessage(probe.stdoutCaptured, format));
    }

    // Publish atomically with link(2): the hard link fails with EEXIST if
    // the destination exists, so an existing file is never touched and
    // two racing jobs cannot clobber each other. The link points at the
    // staged inode, so the destination is complete the moment it appears;
    // the workspace copy is removed by the JobWorkspace destructor.
    const std::string baseName =
        isLocal ? request.localInput.stem().string() : request.video.videoId;
    const std::filesystem::path destination =
        config_.outputDirectory /
        ("output_" + baseName + "." + std::string(formatExtension(format)));
#if defined(__unix__) || defined(__APPLE__)
    if (::link(stagedPath.c_str(), destination.c_str()) != 0) {
        if (errno == EEXIST) {
            throw Error(ErrorKind::kOutputExists,
                        "destination already exists: " + destination.string());
        }
        throw Error(ErrorKind::kPublishFailed, "could not publish output to " +
                                                   destination.string() + ": " +
                                                   std::strerror(errno));
    }
#else
    std::error_code renameEc;
    std::filesystem::rename(stagedPath, destination, renameEc);
    if (renameEc) {
        throw Error(ErrorKind::kPublishFailed, "could not publish output to " +
                                                   destination.string() + ": " +
                                                   renameEc.message());
    }
#endif

    JobResult result;
    result.videoId = baseName;
    result.format = format;
    result.outputPath = destination;
    result.mimeType = formatMimeType(format);
    std::error_code sizeEc;
    result.bytesWritten = std::filesystem::file_size(destination, sizeEc);
    if (sizeEc)
        result.bytesWritten = 0;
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
        if (stopping_)
            return;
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
        if (worker.joinable())
            worker.join();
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

void JobQueue::setStartCallback(StartCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    startCallback_ = std::move(callback);
}

void JobQueue::setCompletionCallback(CompletionCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    completionCallback_ = std::move(callback);
}

std::shared_future<JobResult> JobQueue::submit(
    const ConversionRequest& request) {
    auto pending = std::make_shared<Pending>();
    pending->request = request;
    std::shared_future<JobResult> future =
        pending->promise.get_future().share();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Pending jobs reserve available workers immediately. Only jobs
        // beyond those reservations use a waiting slot.
        const std::size_t availableWorkers = maxConcurrent_ - active_;
        const std::size_t pendingJobs = queue_.size();
        if (stopping_ || (pendingJobs >= availableWorkers &&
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
            if (stopping_)
                return;
            pending = queue_.front();
            queue_.pop_front();
            ++active_;
        }
        {
            StartCallback startCallback;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                startCallback = startCallback_;
            }
            if (startCallback) {
                startCallback(pending->request);
            }
        }
        bool ok = true;
        JobResult result;
        std::string errorMessage;
        int errorKind = 0;
        try {
            result = service_.convert(pending->request);
            ok = true;
        } catch (const Error& e) {
            ok = false;
            errorKind = static_cast<int>(e.kind());
            errorMessage = e.what();
        } catch (const std::exception& e) {
            ok = false;
            errorKind = static_cast<int>(ErrorKind::kInternal);
            errorMessage = e.what();
        } catch (...) {
            ok = false;
            errorKind = static_cast<int>(ErrorKind::kInternal);
            errorMessage = "unexpected failure";
        }
        if (ok) {
            pending->promise.set_value(result);
        } else {
            pending->promise.set_exception(std::make_exception_ptr(
                Error(ErrorKind::kInternal, errorMessage)));
        }
        {
            // Call the completion callback on this worker thread, never a
            // new one. Copy the callback out under the lock so a fast
            // callback cannot race shutdown.
            CompletionCallback callback;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                callback = completionCallback_;
            }
            if (callback) {
                callback(pending->request, ok, result, errorKind, errorMessage);
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            --active_;
        }
        idleCv_.notify_all();
    }
}

}  // namespace yt2mp3
