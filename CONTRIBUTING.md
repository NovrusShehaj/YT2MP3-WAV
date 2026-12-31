# Contributing

The same commands CI runs. Run them before opening a PR.

## Prerequisites

- C++17 compiler (GCC 13+, Clang 18+, or AppleClang), CMake 3.20+
- `ffmpeg` and `ffprobe` on `PATH` (for the offline integration tests)
- `yt-dlp` on `PATH` (only for live downloads; tests never need the network)
- API build only: cpprestsdk 2.10+, Boost (system), OpenSSL

## Build and test

```sh
cmake -S . -B build -DBUILD_API=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure --no-tests=error
cmake --install build --prefix build/install   # -> build/install/bin/yt2mp3
```

API-enabled build:

```sh
cmake -S . -B build-api -DBUILD_API=ON
cmake --build build-api -j
ctest --test-dir build-api --output-on-failure --no-tests=error
sh tests/http_lifecycle_test.sh build-api/yt2mp3-API 18099
```

Sanitizers (Linux):

```sh
cmake -S . -B build-asan -DBUILD_API=OFF -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure --no-tests=error
```

The API build is also run under AddressSanitizer (without UBSan, whose
vptr check trips inside cpprestsdk headers) so shutdown and registry
lifetime bugs are caught:

```sh
cmake -S . -B build-api-asan -DBUILD_API=ON -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer -Wall -Wextra" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address"
cmake --build build-api-asan -j
ASAN_OPTIONS=detect_leaks=1 ctest --test-dir build-api-asan \
  --output-on-failure --no-tests=error
```

## Test layers

| Layer | Where | Needs network? |
| --- | --- | --- |
| Parser unit tests | `tests/test_parser.cpp` | no |
| Fake-runner service tests | `tests/test_service.cpp` | no |
| Real process runner | `tests/test_process_runner.cpp` | no |
| Offline FFmpeg integration | `tests/test_integration.cpp` + `tests/generate_fixture.sh` | no |
| HTTP lifecycle | `tests/http_lifecycle_test.sh` | no (stub tools) |
| OpenAPI contract | `tests/openapi_check.py` | no |
| Downloader flag compatibility | `tests/downloader_compat_smoke.sh` | no (loopback fixture) |
| Live downloader smoke | `tests/live_downloader_smoke.sh` | yes (authorized URL) |

Live downloader checks are never part of pull requests. The offline
integration test generates its own fixture from a test pattern and a
sine wave; no downloads are involved.

Downloader compatibility can be checked offline against a locally served
fixture with the exact adapter flags, for any installed tools:

```sh
sh tests/downloader_compat_smoke.sh                    # tools on PATH
sh tests/downloader_compat_smoke.sh /path/to/yt-dlp /path/to/youtube-dl
```

An opt-in live check uses a URL you own or have permission to process:

```sh
YT2MP3_BIN=build/yt2mp3 sh tests/live_downloader_smoke.sh <authorized-url>
```

See `docs/downloader-compatibility.md` for the tested tool versions and
the difference between offline flag compatibility and live extraction.

`tests/http_lifecycle_test.sh` sets `YT2MP3_API_RETENTION_MS` on a test
server to exercise expiry; the default retention is 10 minutes.

## Releases

Before tagging a release, update the version in `CMakeLists.txt` and add a
dated section to `CHANGELOG.md`, then run the Linux/macOS CI matrix and the
full local test commands above. Release tags use `vX.Y.Z`; pushing a tag
triggers `.github/workflows/release.yml`, which builds and tests the CLI,
packages Linux x86_64 and macOS arm64 archives, generates `SHA256SUMS`,
and creates or updates the GitHub release with notes from `CHANGELOG.md`.

## Formatting

C++ is formatted with `clang-format` using `.clang-format` at the repo
root. CI runs this check in the `formatting` job. Check without
rewriting:

```sh
find src tests -type f \( -name '*.cpp' -o -name '*.h' \) -print0 \
  | sort -z | xargs -0 clang-format --dry-run --Werror
```

Python files use 4-space indent and PEP 8 line lengths; shell files use
`sh -n` as a syntax check; CI runs both checks too.

## Editing rules

- Keep the core free of printing and shell calls. It throws
  `yt2mp3::Error`; interfaces map error kinds to exit codes / HTTP statuses.
- Parse user input once at the boundary (`ConversionService::makeRequest`,
  `makeLocalFileRequest`). Strings are never parsed twice.
- All child processes go through `ProcessRunner` with explicit argv arrays.
  Never add `system()` or `popen()`.
- Every job runs in a private workspace inside the destination directory.
  Publish is `link(2)` no-clobber; existing files are never overwritten.
- `ffprobe` is required; nothing publishes without a successful stream check.
