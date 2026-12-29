# YouTube to MP3/MP4/WAV Converter

A reliable local C++ media converter with a CLI and an optional loopback
API. No shell invocation: tools are started with explicit argument arrays
(`posix_spawn`), jobs run in private per-job workspaces, and existing
files are never overwritten.

## Requirements

- C++17 compiler (GCC 13.3 verified; Clang 18.1 present)
- CMake 3.20+
- `ffmpeg` (and `ffprobe`, for stream verification) on `PATH`
- `yt-dlp` (preferred) or `youtube-dl` on `PATH`
- API only: `cpprestsdk`, Boost, OpenSSL (via `-DBUILD_API=ON`)

## Build

```sh
cmake -S . -B build -DBUILD_API=OFF
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The default build produces only the `yt2mp3` CLI. The API is opt-in:

```sh
cmake -S . -B build-api -DBUILD_API=ON
cmake --build build-api -j
```

## CLI

```sh
./build/yt2mp3 --help
./build/yt2mp3 "https://www.youtube.com/watch?v=EtOWvxs0AtQ" --format mp3 --output-dir ./out
./build/yt2mp3 https://youtu.be/EtOWvxs0AtQ --format wav
```

Accepted URLs: `https://www.youtube.com/watch?v=<11-character ID>`,
`https://youtube.com/watch?v=<ID>` (timestamps and other query parameters
are ignored), and `https://youtu.be/<ID>`. Formats: `mp3`, `mp4`, `wav`.
Exit codes: 0 success, 1 failure, 2 invalid input, 3 tool missing,
4 destination exists, 5 timeout.

## Layout

```
src/yt2mp3_core.{h,cpp}   URL parser, format enum, job isolation, publish
src/process_posix.cpp     posix_spawn runner: deadlines, bounded capture
src/main.cpp              CLI (thin; no listener)
src/api_main.cpp          API entry point (BUILD_API only)
tests/                    parser, fake-runner service, real-process tests
```

Use media you own or have permission to process.
