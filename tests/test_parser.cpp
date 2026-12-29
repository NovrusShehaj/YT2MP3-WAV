// Parser tests: no network, no processes. Every case is decided by
// yt2mp3::parseYouTubeUrl / parseFormat alone.
#include "yt2mp3_core.h"

#include <iostream>
#include <string>
#include <vector>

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

void expectValid(const std::string& url, const std::string& expectedId) {
    try {
        auto parsed = yt2mp3::parseYouTubeUrl(url);
        check(parsed.videoId == expectedId,
              "valid URL id for " + url + " (got " + parsed.videoId + ")");
        check(parsed.canonicalUrl ==
                  "https://www.youtube.com/watch?v=" + expectedId,
              "canonical URL for " + url);
    } catch (const std::exception& e) {
        check(false, "valid URL rejected: " + url + " (" + e.what() + ")");
    }
}

void expectInvalid(const std::string& url, const std::string& why) {
    try {
        auto parsed = yt2mp3::parseYouTubeUrl(url);
        check(false, "invalid URL accepted: " + url + " -> " + parsed.videoId +
                         " (" + why + ")");
    } catch (const yt2mp3::Error& e) {
        check(e.kind() == yt2mp3::ErrorKind::kInvalidInput,
              "wrong error kind for " + url + " (" + why + ")");
    } catch (const std::exception&) {
        check(false, "wrong exception type for " + url + " (" + why + ")");
    }
}

void run() {
    // Valid watch links, including the timestamp case the old validator
    // rejected.
    expectValid("https://www.youtube.com/watch?v=EtOWvxs0AtQ", "EtOWvxs0AtQ");
    expectValid("https://youtube.com/watch?v=EtOWvxs0AtQ", "EtOWvxs0AtQ");
    expectValid("https://www.youtube.com/watch?v=EtOWvxs0AtQ&t=5",
                "EtOWvxs0AtQ");
    expectValid("https://www.youtube.com/watch?t=5&v=EtOWvxs0AtQ",
                "EtOWvxs0AtQ");
    expectValid("https://www.youtube.com/watch?v=EtOWvxs0AtQ&list=PLx",
                "EtOWvxs0AtQ");
    expectValid("https://www.youtube.com/watch?v=a_b-cdef123", "a_b-cdef123");
    // Valid short links.
    expectValid("https://youtu.be/EtOWvxs0AtQ", "EtOWvxs0AtQ");
    expectValid("https://youtu.be/EtOWvxs0AtQ?t=42", "EtOWvxs0AtQ");

    // The four inputs the review harness observed (three accepted by the
    // old validator, one rejected for the wrong reason).
    expectInvalid("https://www.youtube.com/watch?v=abc", "too short");
    expectInvalid("https://www.youtube.com/watch?v=ab'cd", "bad chars");
    expectInvalid("https://www.youtube.com/watch?v=a/b", "slash in ID");
    // (v=abcdefghijk&t=5 is now valid, above.)

    // Scheme / host / authority attacks.
    expectInvalid("http://www.youtube.com/watch?v=EtOWvxs0AtQ", "http");
    expectInvalid("https://www.youtube.com.evil.com/watch?v=EtOWvxs0AtQ",
                  "lookalike host");
    expectInvalid("https://youtube.com.evil.com/watch?v=EtOWvxs0AtQ",
                  "lookalike host");
    expectInvalid("https://evil-youtube.com/watch?v=EtOWvxs0AtQ", "host");
    expectInvalid("https://www.youtube.com:8080/watch?v=EtOWvxs0AtQ", "port");
    expectInvalid("https://user@youtube.com/watch?v=EtOWvxs0AtQ",
                  "credentials");
    expectInvalid("https://www.youtube.com@evil.com/watch?v=EtOWvxs0AtQ",
                  "credentials");
    expectInvalid("https://youtu.be.evil.com/EtOWvxs0AtQ", "short lookalike");
    expectInvalid("https://youtu.be:443/EtOWvxs0AtQ", "short port");
    expectInvalid("ftp://www.youtube.com/watch?v=EtOWvxs0AtQ", "ftp");
    expectInvalid("//www.youtube.com/watch?v=EtOWvxs0AtQ", "no scheme");

    // Parameter problems.
    expectInvalid("https://www.youtube.com/watch?v=EtOWvxs0AtQ&v=aaaaaaaaaaa",
                  "duplicate v");
    expectInvalid("https://www.youtube.com/watch", "missing v");
    expectInvalid("https://www.youtube.com/watch?t=5", "missing v");
    expectInvalid("https://www.youtube.com/watch?v=", "empty v");
    expectInvalid("https://www.youtube.com/watch?v=EtOWvxs0At",
                  "10 characters");
    expectInvalid("https://www.youtube.com/watch?v=EtOWvxs0AtQQ",
                  "12 characters");
    expectInvalid("https://www.youtube.com/watch?v=EtOWvxs0At%51",
                  "escaped v");
    expectInvalid("https://www.youtube.com/watch?v=EtOWvxs0AtQ%zz",
                  "bad escape in query");
    expectInvalid("https://youtu.be/EtOWvxs0AtQ?v=EtOWvxs0AtQ",
                  "short link with v parameter");

    // Path problems.
    expectInvalid("https://www.youtube.com/embed/EtOWvxs0AtQ", "embed path");
    expectInvalid("https://www.youtube.com/watch/extra?v=EtOWvxs0AtQ",
                  "extra segment");
    expectInvalid("https://www.youtube.com/?v=EtOWvxs0AtQ", "root path");
    expectInvalid("https://youtu.be/", "no ID");
    expectInvalid("https://youtu.be/EtOWvxs0AtQ/extra", "two segments");
    expectInvalid("https://youtu.be/EtOWvxs0At", "short ID");
    expectInvalid("https://youtu.be/EtOWvxs0AtQQ", "long ID");

    // Garbage.
    expectInvalid("", "empty");
    expectInvalid("not a url", "garbage");
    expectInvalid("https://www.youtube.com/watch?v=EtOWvxs0AtQ ", "space");

    // Formats: only the three exact spellings, case-sensitive.
    check(yt2mp3::parseFormat("mp3") == yt2mp3::OutputFormat::kMp3, "mp3");
    check(yt2mp3::parseFormat("mp4") == yt2mp3::OutputFormat::kMp4, "mp4");
    check(yt2mp3::parseFormat("wav") == yt2mp3::OutputFormat::kWav, "wav");
    for (const char* bad : {"MP3", "Mp3", "ogg", "mp3 ", "", "audio"}) {
        try {
            yt2mp3::parseFormat(bad);
            check(false, std::string("bad format accepted: '") + bad + "'");
        } catch (const yt2mp3::Error& e) {
            check(e.kind() == yt2mp3::ErrorKind::kInvalidInput,
                  std::string("bad format kind for '") + bad + "'");
        }
    }
    check(std::string(yt2mp3::formatExtension(yt2mp3::OutputFormat::kMp3)) ==
              "mp3",
          "mp3 extension");
    check(std::string(yt2mp3::formatMimeType(yt2mp3::OutputFormat::kMp4)) ==
              "video/mp4",
          "mp4 mime type");
    check(std::string(yt2mp3::formatMimeType(yt2mp3::OutputFormat::kWav)) ==
              "audio/wav",
          "wav mime type");
}

}  // namespace

int main() {
    run();
    std::cout << "parser: " << checks << " checks, " << failures
              << " failures\n";
    return failures == 0 ? 0 : 1;
}
