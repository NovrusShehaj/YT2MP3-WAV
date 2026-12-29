# YT2MP3-WAV implementation roadmap

Reviewed commit `9441fef`. Aim for a reliable local C++ media converter with a CLI and an optional loopback API. A reviewer should be able to build it from a clean checkout, run an offline demo and understand how it handles failures. Keep network downloads optional for the demo. Use media you own or have permission to process.

## Review evidence

- Fresh out-of-tree CMake configuration stopped at missing cpprestsdk. FFmpeg was also absent. Full builds, live downloads and HTTP behavior remain unverified.
- Compiled `YT2MP3.cpp` with GCC in C++11 mode using a renamed entry point and a stub for the listener. Called only the URL validator. It accepted watch URLs ending in `v=abc`, `v=ab'cd` and `v=a/b`, and rejected `v=abcdefghijk&t=5`. No external commands were executed by the harness.
- The remaining findings come from source and tracked-file inspection. There are no tracked tests or CI workflows. Line references below refer to the reviewed commit.

## P0 · Remove release blockers

Keep the listener disabled until the command execution and job isolation work passes tests. Each numbered section is a suggested pull request, in dependency order.

### 1. Make both entry points buildable and independent

- [x] Correct `yt2mp3.cpp` in CMakeLists.txt and `yt2mp3.h` in yt2mp3-API.cpp to match the uppercase filenames on case-sensitive systems. Include standard headers directly where used. (Legacy files replaced by `src/`; no stale mixed-case names remain.)
- [x] Split YT2MP3.cpp into a core library and CLI main. Give the API its own main. Today the sole target is `yt2mp3-API`, and line 72 starts the server before the first prompt. Remove the cross-dependency on `main_API()`. (Done: `yt2mp3_core` library, `src/main.cpp`, `src/api_main.cpp`; no `main_API` symbol exists.)
- [x] Add a default-off `BUILD_API` option. Scope cpprestsdk, Boost and OpenSSL discovery and linkage to that target. Use target-level compile features. Adopt C++17 if using std::filesystem and document the change. (Done: C++17 via `cxx_std_17`; `BUILD_API=ON` configure fails cleanly with exit 1 when cpprestsdk is absent.)
- [x] Replace the busy loop at yt2mp3-API.cpp:44 with a blocking shutdown wait. Close the listener on termination and return nonzero on bind failure. Add CTest and a CLI help smoke test. (Re-verified 2026-12-29 against cpprestsdk 2.10.19: `src/api_main.cpp` compiles with `-Wall -Wextra` and links. Handler uses `web::http::http_request`; shutdown uses a self-pipe with an async-signal-safe handler (no mutex/condition variable). Runtime evidence: `Listening on http://localhost:8080/`; 400s for missing/invalid input; second instance exits 1 with "bind: Address already in use"; `/proc/<pid>/stat` utime+stime stayed 0 ticks across 3 idle seconds; SIGTERM logged "Shutting down." and released the port. The handler no longer converts on a listener thread: it submits to the bounded `JobQueue` and awaits the job. Saturation answers 429 (`TooManyRequests`), verified live. API stays default-off.)

**Pass when** a fresh Linux checkout builds the CLI without web dependencies, help exits without binding a port, and an API-enabled build starts separately, idles without spinning, fails clearly on a busy port and releases the port on shutdown.

### 2. Stop passing user input to a shell

YT2MP3.cpp:13–52 accepts almost any text after `v=`, uses it in filenames and interpolates both ID and URL into `system()`. The downloader uses fragile quoting and FFmpeg receives unquoted paths. This creates a command injection risk for both interfaces.

- [x] Replace the regex and substring pair with one parser returning a validated ID. Initially accept HTTPS watch links on exact youtube.com and www.youtube.com hosts and single-ID youtu.be links. Require one 11-character ID from `[A-Za-z0-9_-]`. Reject credentials, custom ports, duplicate IDs, malformed escapes and unexpected paths. Ignore supported timestamp parameters and rebuild a canonical watch URL from the ID. (Done: `parseYouTubeUrl` in `src/yt2mp3_core.cpp`; covered by `test_parser`. Download fix, 2026-12-29: audio-only jobs now request `input.wav`, because yt-dlp's `--extract-audio --audio-format wav` rewrites the `-o` extension; verified against yt-dlp 2024.04.09, whose extraction produced a `.wav` file for an `input.mp4` template.)
- [x] Parse format once into an enum. Have both interfaces call the same validation and conversion service. Remove the API's separate extraction step at line 25. (Done: `OutputFormat` + `parseFormat`; CLI and API both validate via the core and call `ConversionService::convert`. Parse-once tightened 2026-12-29: `ConversionService::makeRequest()` validates URL and format once and returns a `ConversionRequest` carrying the parsed ID and enum; both entry points pass that request to `convert(const ConversionRequest&)`, so no string is parsed twice. Covered by `test_service` makeRequest/request-overload checks.)
- [x] Replace both shell calls with an injectable process runner using explicit argument arrays, for example posix_spawn on Linux/macOS. Resolve trusted tool paths at startup. Disable playlists and interactive prompts. Capture bounded diagnostics, distinguish spawn failures from nonzero exits and enforce deadlines with child cleanup. (Done: `ProcessRunner`/`PosixProcessRunner`; `grep -rn "system(\|popen(" src tests` returns no calls; deadlines use SIGTERM then SIGKILL and reap the child, verified by `test_process_runner`. Found and fixed a glibc bug during verification: `posix_spawnattr_setpgroup` needs the `POSIX_SPAWN_SETPGROUP` flag or the child stays in the parent's group and `kill(-pid)` signals the wrong group. Diagnostic files fixed 2026-12-29: the service passes `diagnosticsDirectory` inside the job workspace, so child stdout/stderr counts toward the workspace cap and is removed with the workspace; when the runner allocates its own temp files they are deleted on every path including spawn failure. Verified: a failed spawn leaves zero files in `/tmp` and a run leaves zero `yt2mp3-err-*`/`yt2mp3-out-*` files; `test_process_runner` asserts both.)
- [x] Test with a recording fake runner. Cover valid watch and short links, the four observed inputs, lookalike hosts, duplicate parameters, unsupported formats and paths containing spaces. (Done: `test_parser` + `test_service` with a recording fake runner; space-containing paths are handled by argv-array construction and exercised by the echo test.)

**Pass when** invalid requests start zero processes, valid requests pass the expected individual arguments, no shell invocation remains and a stalled child is terminated and reaped.

### 3. Isolate jobs and preserve existing files

YT2MP3.cpp:33–67 uses predictable working-directory paths keyed only by video ID. Repeated jobs can reuse stale input, collide or wait for overwrite confirmation. Failed jobs leave files behind.

- [x] Create a private, unique temporary directory per job with automatic cleanup on every exit. Use fixed internal filenames. Keep API output under a configured root and allow CLI users to choose an output directory. (Done: RAII `JobWorkspace`, `0700`, fixed internal names; CLI `--output-dir`, API uses `.`. Workspace now lives *inside the destination directory* so publish is same-filesystem. Relative output dirs are canonicalized at construction; verified end-to-end with stub tools: fresh run exit 0, repeat run exit 4 with the published file byte-identical.)
- [x] Stage output on the destination filesystem. Verify success and expected streams before publishing with a no-clobber operation. Return the actual output path and media type from the core. Reserve printing for the CLI. Never describe MP4 as an audio file by default. (Done and hardened: verification is now mandatory, not optional. `ConversionService` rejects a config without `ffprobe` (`kToolMissing`), the CLI and API exit 3 when ffprobe is missing, and the job body refuses to publish without a successful probe. ffprobe errors are fatal (previously a probe error published anyway); staged file is re-checked for existence and cap before publish; `link(2)` no-clobber publish; `JobResult` with path + MIME type; CLI prints the MIME type, never "audio file" for MP4. Covered by `test_service` missing-ffprobe, probe-failure and wrong-streams cases.)
- [x] Run FFmpeg with stdin disabled and an explicit overwrite policy. Bound job duration, disk usage and concurrent jobs. Cancel child processes before removing their workspace. (-nostdin, explicit -y, per-step deadlines, and child cancellation before workspace teardown are done. The size bound is enforced *while* the child runs: `ProcessRequest::onProgress` reports `aborted` when the workspace exceeds `maxWorkspaceBytes` (1 GiB), and the runner terminates and reaps the child. Concurrency bound done 2026-12-29: a `JobQueue` with a fixed worker pool (2 concurrent, 8 queued in the API) runs conversions off the listener thread; `submit()` throws `kBusy` when saturated and the API answers 429. Verified live against cpprestsdk 2.10.19 with a slow stub: 12 parallel requests produced 2×429, 2 in flight, 8 queued, the rest 200. `test_service` covers active/queued counts and saturation; unit tests cover the queue. Real media conversion remains unverified (no ffmpeg on this machine).)

**Pass when** two simultaneous requests for one ID produce independent results, an existing file remains byte-for-byte unchanged, and failed downloads, timeouts and conversion errors leave no partial published files or abandoned workspaces.

## P1 · Deliver a dependable local product

### 4. Make conversion behavior explicit

- [ ] Add CLI flags for source, format and output directory, plus help, version and useful exit codes. Keep interactive prompts optional. Support a local input file in the CLI for repeatable offline tests. Keep local paths out of the HTTP request schema.
- [ ] Put the downloader behind a small adapter. Evaluate yt-dlp against youtube-dl with an authorized sample. Document the tested version, check required tools up front and report missing codecs clearly. Request audio-only input for MP3/WAV instead of always downloading video. Use the actual downloaded path.
- [ ] Define output profiles. Preserve MP3 stereo 44.1 kHz at 192 kb/s, specify PCM 16-bit WAV, and stream-copy compatible MP4 tracks with a documented fallback for incompatible codecs. Report missing required streams explicitly.

**Pass when** an offline fixture generated from a test pattern and silence converts to all three formats. Use ffprobe to check container, streams, codec, duration tolerance and audio properties. Include a silent video with no audio track as a negative case for audio extraction.

### 5. Give the API a bounded request lifecycle

- [ ] Replace side-effecting GET at yt2mp3-API.cpp:10–36 with `POST /v1/conversions` accepting JSON fields `url` and `format`. Keep loopback binding, require a local bearer token, restrict request size and reject unsupported content types. Document migration from GET.
- [ ] Move work off listener threads into a bounded worker queue. Return 202 and a job ID. Provide authenticated status and result endpoints using opaque IDs. Map IDs to owned files server-side. Define retention and cleanup for completed jobs.
- [ ] Return stable JSON errors. Use 400 for invalid fields, 401 for missing credentials, 404 for unknown jobs, 429 for saturation and a generic 500 for unexpected failures. Current code returns exception text and treats invalid formats as server errors. Log job ID, stage, elapsed time and exit status without tokens or raw URLs.

**Pass when** HTTP tests cover malformed JSON, invalid input, unauthorized access, queue limits, success, failed jobs, expired results and shutdown during work. GET must never launch a conversion. Publish an OpenAPI contract and test its examples.

### 6. Automate regression checks

- [ ] Start CI with PR 1 and extend it in every PR. Build on Linux and macOS with the API disabled and enabled. Run CTest with failure output and fail on an empty suite. Add compiler warnings and a Linux AddressSanitizer/UndefinedBehaviorSanitizer job.
- [ ] Separate parser unit tests, fake-process service tests, real offline FFmpeg integration tests and HTTP tests. Reserve live downloader checks for an opt-in smoke test. Avoid network-dependent assertions in pull requests.
- [ ] Add formatting checks and a short contributor guide with the same commands used in CI.

**Pass when** a clean clone passes the matrix and a deliberately broken validator test fails CI. Restore the test before merging.

## P2 · Prepare a portfolio release

### 7. Clean the repository and make the first run reproducible

- [ ] Add .gitignore entries for build trees, generated media, local binaries and .DS_Store. Remove already tracked generated files from the index while preserving local copies. Review `build/`, `yt2mp3`, `MKV/`, `MP3/` and `MP4/` individually. Keep fixture generation scripts in source control.
- [ ] Repair README.md. Remove the outer Markdown fence, trailing explanation and unrelated SFML shell changes. Replace the placeholder clone URL with `https://github.com/NovrusShehaj/YT2MP3-WAV.git`. Match binary paths to CMake outputs and replace the obsolete project tree. Confirm the intended license with the owner before adding the missing MIT file or correcting the claim.
- [ ] Lead with a short terminal demo using the offline fixture, a sample result and a diagram showing CLI/API → core → tool adapters → output. Explain why shell-free execution and per-job storage matter. Include supported platforms, tool versions, limitations and troubleshooting.
- [ ] Add an install target, changelog and tagged release with tested platform artifacts and checksums. Include one reproducible benchmark comparing audio-only and full-video downloads on the same authorized input. Report measured bytes and elapsed time with environment details.

**Pass when** a reviewer can follow the README from a fresh checkout through the offline demo and tests, inspect the output and finish with a clean Git status.

## Suggested milestones

| Milestone | Scope | Evidence to publish |
| --- | --- | --- |
| 0.1 CLI preview | 1–4 plus CLI CI and README cleanup | Clean build, offline demo, failure and collision tests |
| 0.2 local API | 5–6 | OpenAPI examples, lifecycle tests, CI matrix |
| 1.0 portfolio release | 7 and all earlier checks | Tagged artifacts, architecture diagram, measured results |

Defer a GUI, playlists and public hosting until the local release is reliable. Public hosting would require a separate deployment and abuse-prevention review.
