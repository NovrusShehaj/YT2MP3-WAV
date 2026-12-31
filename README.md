# YouTube to MP3/MP4/WAV Converter

A reliable local C++ media converter with a CLI and an optional loopback
HTTP API. Use media you own or have permission to process.

No shell invocation: tools are started with explicit argument arrays via
`posix_spawn`. Every job gets a private workspace inside the destination
directory, and published files are created with an atomic no-clobber
operation.

## Quick start and offline demo

Clone the repository and build the default CLI-only target:

```sh
git clone https://github.com/NovrusShehaj/YT2MP3-WAV.git
cd YT2MP3-WAV
cmake -S . -B build -DBUILD_API=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure --no-tests=error
```

Generate an owned test fixture, convert it offline (no network or
downloader involved), and inspect the result:

```sh
sh tests/generate_fixture.sh build/fixture
./build/yt2mp3 --input build/fixture/sample.mp4 --format mp3 --output-dir build/demo
ffprobe -v error \
  -show_entries stream=codec_name,sample_rate,channels:format=duration \
  -of default=nw=1 build/demo/output_sample.mp3
```

Sample output:

```text
wrote build/fixture/sample.mp4 and build/fixture/silent.mp4
Saved audio/mpeg file as /path/to/YT2MP3-WAV/build/demo/output_sample.mp3
codec_name=mp3
sample_rate=44100
channels=2
duration=3.056327
```

The same fixture converts to WAV and MP4 with `--format wav` and
`--format mp4`; the integration test checks those profiles, including that
compatible H.264/AAC MP4 streams are copied without re-encoding. A
video-only fixture (`build/fixture/silent.mp4`) exercises the negative
audio-extraction case.

## Architecture and design

```text
CLI (src/main.cpp) ───┐
                      ├──> yt2mp3_core
API (src/api_main.cpp)┘      │  URL/format parsing -> ConversionService
                             │  JobQueue (bounded workers)
                             │
              ┌──────────────┼───────────────┐
              v              v               v
       yt-dlp/youtube-dl   ffmpeg          ffprobe
       download adapter    conversion      required stream/codec check
              └──────────────┼───────────────┘
                             v
              private per-job workspace (inside output dir)
                             │
                             v
              atomic no-clobber link(2) -> output
```

- **Shell-free execution:** the downloader and FFmpeg/ffprobe receive
  explicit argv arrays; user input is never interpolated into a shell
  command. Deadlines terminate the whole child process group and reap it.
- **Per-job storage:** each job gets a unique `0700` workspace on the
  destination filesystem. Failures leave no partial published file, and
  the workspace is removed on every exit path.
- **No overwrite:** publishing uses `link(2)`; an existing destination is
  preserved byte-for-byte and reported as exit code 4 (API job failure
  code `output_exists`).
- **Mandatory verification:** `ffprobe` is required; a missing stream or a
  codec/profile mismatch is fatal and nothing is published.

## Install

```sh
cmake --install build --prefix build/install
./build/install/bin/yt2mp3 --version
```

With `-DBUILD_API=ON`, the same command also installs
`bin/yt2mp3-API`.

Tagged `v*` releases publish Linux x86_64 and macOS arm64 CLI archives,
each containing the installed `bin/yt2mp3` plus this README, `LICENSE`,
`CHANGELOG.md` and API/downloader docs, with a combined `SHA256SUMS`
file. The API is built from source with `-DBUILD_API=ON`.

## CLI

```sh
./build/yt2mp3 --help
./build/yt2mp3 "https://www.youtube.com/watch?v=EtOWvxs0AtQ" --format mp3 --output-dir ./out
./build/yt2mp3 --format wav https://youtu.be/EtOWvxs0AtQ
./build/yt2mp3 --input build/fixture/sample.mp4 --format wav --output-dir build/demo
```

Accepted URLs: `https://www.youtube.com/watch?v=<11-character ID>`,
`https://youtube.com/watch?v=<ID>` (supported timestamp/query parameters
are ignored) and `https://youtu.be/<ID>`. Formats are `mp3`, `mp4` and
`wav` (case-sensitive). Local `--input` files need no downloader.

Exit codes: `0` success, `1` failure, `2` invalid input, `3` tool missing,
`4` destination exists, `5` timeout.

Output profiles:

- **MP3:** stereo 44.1 kHz, 192 kb/s, `libmp3lame`.
- **WAV:** stereo 44.1 kHz, 16-bit PCM (`pcm_s16le`).
- **MP4:** compatible H.264 video and AAC audio are stream-copied
  unchanged; incompatible codecs fall back to libx264 (`veryfast`, CRF 23)
  + AAC 192 kb/s.

## Loopback API

The API is opt-in. Build it with cpprestsdk, Boost and OpenSSL installed:

```sh
cmake -S . -B build-api -DBUILD_API=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-api -j
ctest --test-dir build-api --output-on-failure --no-tests=error
YT2MP3_API_TOKEN=dev-token YT2MP3_API_PORT=8080 ./build-api/yt2mp3-API
```

- Binds `127.0.0.1` only; every request needs
  `Authorization: Bearer <token>`. If `YT2MP3_API_TOKEN` is unset, a
  random token is generated and printed once at startup.
- `POST /v1/conversions` with `{"url":"...","format":"mp3"}` returns
  `202` and an opaque `jobId`; work runs on a bounded queue (2 concurrent,
  8 waiting).
- `GET /v1/jobs/{id}` reports `queued`, `running`, `succeeded` or
  `failed`; `GET /v1/jobs/{id}/result` returns the converted file.
- `GET /v1/conversions` answers `405` and never starts a conversion.
- Completed results are retained for 10 minutes by default (override with
  `YT2MP3_API_RETENTION_MS`) and at most 64 job records are kept.
- Errors use stable JSON `{"error":{"code":"...","message":"..."}}` with
  `400/401/404/405/413/415/429/500` status codes.

The contract lives in [`docs/openapi.yaml`](docs/openapi.yaml). Local-file
inputs are deliberately rejected by the API.

## Supported platforms and tested tools

- **Platforms:** Linux and macOS (POSIX `posix_spawn`). No Windows build
  is provided.
- **Build:** C++17 compiler (GCC 13.3 and Clang 18.1 exercised locally),
  CMake 3.20+.
- **Media tools:** `ffmpeg` and `ffprobe` on `PATH` (ffmpeg 6.1.1 and
  N-131092 verified); MP3 output needs `libmp3lame`, H.264 output needs
  `libx264`.
- **Downloaders:** `yt-dlp` is preferred; adapter flags verified with
  yt-dlp 2024.04.09 and youtube-dl 2021.12.17 against an offline fixture.
  Live extraction depends on the tool version and current YouTube
  behavior; keep yt-dlp current. See
  [`docs/downloader-compatibility.md`](docs/downloader-compatibility.md).
- **API dependencies:** cpprestsdk 2.10.19 (Linux verified; Homebrew
  cpprestsdk on macOS), Boost (system), OpenSSL.
- **Test helpers:** Python 3 with PyYAML for the OpenAPI contract test;
  `curl` and Python 3 for the HTTP lifecycle script.

## Limitations

- No GUI, playlists, subtitles or metadata extraction; URLs must be single
  `youtube.com/watch` or `youtu.be` links.
- No Windows implementation; `process_posix.cpp` is POSIX-only.
- Existing destination files are never overwritten.
- The API is loopback-only, keeps job records/results in memory plus the
  working directory, and does not persist jobs across restarts.
- Live downloads and conversion depend on external tools and codec
  support; offline runs use `--input` and the generated fixture.
- The benchmark and release artifacts require an authorized sample and
  tested platform builds; see `CHANGELOG.md` and the P2 plan.

## Troubleshooting

- **Exit 3 / `tool missing`:** install `ffmpeg`, `ffprobe`, and `yt-dlp`
  (or `youtube-dl`) on `PATH`. `ffprobe` is required even for local input.
- **Unknown encoder or codec errors:** your ffmpeg build lacks
  `libmp3lame` or `libx264`; install a full ffmpeg build.
- **Exit 2 / invalid input:** use an exact lowercase format (`mp3`, `mp4`,
  `wav`) and an accepted HTTPS YouTube URL, or `--input` for a local file.
- **Exit 4 / destination exists:** choose another `--output-dir`; the tool
  deliberately refuses to clobber existing files.
- **Exit 5 / timeout:** the downloader or ffmpeg exceeded its deadline and
  was terminated; check network access or tool state.
- **API `401`:** missing/invalid bearer token. **`415`/`413`:** request
  must be `application/json` and at most 64 KiB. **`429`:** bounded queue
  is saturated. **`404`:** unknown or expired job/result.
- **API will not start:** `YT2MP3_API_PORT` may be busy, or ffmpeg/ffprobe
  may be missing from `PATH`.
- **Live download fails:** update yt-dlp; run
  `sh tests/downloader_compat_smoke.sh` to check adapter flags offline, and
  use `tests/live_downloader_smoke.sh <authorized-url>` only on media you
  may process.
- **Integration/OpenAPI tests skipped:** install ffmpeg/ffprobe or PyYAML
  (`python3 -m pip install pyyaml`); CMake reports skipped tests at
  configure time.
- **macOS API configure cannot find OpenSSL:** pass the Homebrew prefix,
  for example
  `-DCMAKE_PREFIX_PATH="$(brew --prefix)" -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@4)"`
  (use the installed `openssl@*` prefix).

## Testing and CI

```sh
ctest --test-dir build --output-on-failure --no-tests=error
sh tests/openapi_check.py docs/openapi.yaml
sh tests/http_lifecycle_test.sh build-api/yt2mp3-API 18099
```

Test layers: parser, fake-runner service, real process runner, offline
FFmpeg integration, OpenAPI contract and HTTP lifecycle. No test touches
the network. CI runs Linux and macOS matrices with `BUILD_API=OFF/ON`, a
formatting job, ASan/UBSan core tests and an AddressSanitizer API build;
see [`.github/workflows/ci.yml`](.github/workflows/ci.yml).

Contributor commands and editing rules are in
[`CONTRIBUTING.md`](CONTRIBUTING.md). The full roadmap is in
[`.agents/implementation-plan.md`](.agents/implementation-plan.md) and the
current release work is tracked in
[`.agents/p2-implementation-plan.md`](.agents/p2-implementation-plan.md).

## Repository layout

```text
src/yt2mp3_core.{h,cpp}   URL parser, format enum, profiles, job service, queue
src/process_posix.cpp     posix_spawn runner: deadlines, bounded capture
src/main.cpp              CLI entry point
src/api_main.cpp          optional loopback HTTP API entry point
tests/                    parser/service/process/integration/HTTP/OpenAPI tests
tests/generate_fixture.sh offline audio/video fixture generator
docs/openapi.yaml         API contract
docs/downloader-compatibility.md  tested downloader versions and flags
.github/workflows/ci.yml  Linux/macOS/formatting/sanitizer CI
.agents/                  implementation roadmaps
CMakeLists.txt            build, tests and install rules
CHANGELOG.md              notable changes
CONTRIBUTING.md           contributor workflow
```

## License

MIT License. See [`LICENSE`](LICENSE).
