# Changelog

All notable changes to YT2MP3-WAV are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); release versions
are assigned when artifacts are tagged.

## [1.0.0] - 2026-12-29

### Added

- MIT `LICENSE` file and README license section.
- GitHub Actions release workflow for `v*` tags: Linux x86_64 and macOS
  arm64 CLI archives with combined `SHA256SUMS` attached to the release.
- CMake `install()` rules for `yt2mp3` and optional `yt2mp3-API`.
- Offline fixture-driven integration tests with real ffmpeg/ffprobe stream
  verification.
- Bounded worker queue and loopback HTTP API (`POST /v1/conversions`,
  authenticated status/result endpoints, OpenAPI contract, retention and
  clean shutdown handling).
- CLI flags for `--input`, `--url`, `--format`, `--output-dir`, `--help`
  and `--version` with documented exit codes.
- Downloader adapter for `yt-dlp`/`youtube-dl` with offline compatibility
  smoke checks and an opt-in live smoke check.
- Linux/macOS CI with API off/on, formatting, OpenAPI and sanitizer jobs.
- Contributor guide and downloader compatibility notes.

### Changed

- Replaced shell command execution with `posix_spawn` argv execution and
  per-job private workspaces inside the destination directory.
- Tightened URL/format parsing at the boundary; invalid requests start no
  processes.
- MP4 conversion stream-copies compatible H.264/AAC tracks and only
  re-encodes when the copy fails or output codecs do not match the profile.

### Fixed

- CLI option-order parsing for `--format wav <url>`.
- Shutdown use-after-free between worker callbacks and the job registry.
- Active jobs now report `running`; expiry runs on a timer and the
  64-record cap is enforced at admission.
- Removed tracked build caches and generated media from the repository.
