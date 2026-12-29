# YT2MP3-WAV P2 implementation plan

Scope: **P2 · Prepare a portfolio release** (section 7 of
`.agents/implementation-plan.md`), starting from commit `192b165`.

Goal: a reviewer can clone the repository, follow the README from a clean
checkout through an offline demo and the test suite, inspect a real
converted file, and finish with a clean Git status.

## Baseline audit (2026-12-29)

- `.gitignore` already covers build trees, local binaries, generated media
  and `.DS_Store`; `build/` was removed from the index in `192b165` while
  preserving local files.
- Still tracked from the original upload:
  - `.DS_Store` (6.1 KiB)
  - `yt2mp3` (482 KiB Mach-O arm64 binary, not the current CMake output)
  - `MKV/temp.mkv` (71 MiB), `MKV/temp_EtOWvxs0AtQ.mkv` (19 MiB)
  - `MP3/output_EtOWvxs0AtQ.mp3` (2.9 MiB)
  - `MP4/temp_EtOWvxs0AtQ.mp4` (71 MiB)
- `tests/generate_fixture.sh` is the source-controlled fixture generator
  and stays tracked.
- README is already free of the outer Markdown fence, trailing
  explanation and unrelated SFML shell material noted in the original
  review, but still lacks the clone URL, terminal demo, architecture
  diagram, install target/instructions, supported-platform and tool
  versions, limitations, troubleshooting, complete repository layout and
  license status. Its CLI examples use the current `build/yt2mp3` path.
- `CMakeLists.txt` has no `install()` target. There is no `CHANGELOG.md`,
  no tagged release, no packaged artifacts/checksums, and no recorded
  benchmark.
- `.perch/` is untracked local tooling state (not project source).
- Local verification for this plan uses real ffmpeg/ffprobe 6.1.1,
  cpprestsdk 2.10.19 and the existing CTest suite; tests remain offline.

## P2.1 Repository hygiene

- [x] Add/complete `.gitignore` entries for build trees, generated media,
  local binaries, `.DS_Store` and local tooling state (`.perch/`); also
  ignored Python bytecode (`__pycache__/`, `*.pyc`) and `cmake-build-*`.
- [x] Remove all still-tracked generated files from the index while
  preserving local copies:
  - [x] `.DS_Store`
  - [x] `yt2mp3` (old Mac binary)
  - [x] `MKV/` (`temp.mkv`, `temp_EtOWvxs0AtQ.mkv`)
  - [x] `MP3/` (`output_EtOWvxs0AtQ.mp3`)
  - [x] `MP4/` (`temp_EtOWvxs0AtQ.mp4`)
- [x] Confirm `build/` is untracked/ignored and no build output is staged.
- [x] Keep `tests/generate_fixture.sh` and all source/test/CI files.
- [x] Verify `git status --short` has no generated artifacts or tooling
  noise (local copies remain in the working tree but are ignored).

## P2.2 README repair and onboarding

- [x] Clone URL points to
  `https://github.com/NovrusShehaj/YT2MP3-WAV.git`; no placeholders.
- [x] Lead with a short terminal demo using the generated offline fixture
  (`tests/generate_fixture.sh`), the CLI `--input` path, a sample result
  path and ffprobe output.
- [x] Include an architecture diagram showing CLI/API -> core -> tool
  adapters -> output.
- [x] Explain why shell-free execution (`posix_spawn`, explicit argv) and
  per-job storage/atomic no-clobber publishing matter.
- [x] Document build, test, API build and install commands matching CMake
  outputs (`build/yt2mp3`, `build/yt2mp3-API`).
- [x] Document supported platforms (Linux/macOS), tested compiler/tool
  versions (including yt-dlp 2024.04.09, youtube-dl 2021.12.17 offline
  flag compatibility, ffmpeg/ffprobe), API dependencies and limitations.
- [x] Add a troubleshooting section (missing tools/codecs, exit codes,
  API auth/port/queue errors, no-overwrite behavior, live downloader
  constraints).
- [x] Replace the obsolete project tree with the current layout including
  `tests/`, `docs/`, `.github/` and `.agents/` references.
- [x] Resolve license: MIT confirmed by owner; added `LICENSE`
  (Copyright 2026 Novrus Shehaj) and updated README license section.

## P2.3 Install target, changelog and release

- [x] Add CMake `install()` rules for `yt2mp3` and optional `yt2mp3-API`
  using `GNUInstallDirs`; verified `cmake --install` for both OFF and ON
  builds and ran the installed CLI (`1.0.0`).
- [x] Add `CHANGELOG.md` with the dated `[1.0.0] - 2026-12-29` release
  section and the release-workflow entry.
- [x] Keep version metadata consistent between CMake project version and
  CLI `--version`: `project(... VERSION 1.0.0)` feeds `YT2MP3_VERSION`,
  and `yt2mp3 --version` prints `yt2mp3 1.0.0`.
- [x] Prepare build/package/checksum procedure: `.github/workflows/release.yml`
  builds/tests CLI on Linux x86_64 and macOS arm64, packages archives with
  README/LICENSE/CHANGELOG/docs, generates combined `SHA256SUMS`, and
  creates/updates the GitHub release from CHANGELOG notes. Verified the
  Linux archive/checksum/release-notes steps locally.
- [ ] Create and push the `v1.0.0` tag so the release workflow publishes
  the artifacts/checksums on GitHub.

## P2.4 Reproducible download benchmark

- [ ] Add an opt-in benchmark script that accepts one authorized YouTube
  URL and compares audio-only download (MP3/WAV path) against full-video
  download (MP4 path) using the same input.
- [ ] Record output bytes and elapsed time for each path, plus environment
  details (OS, CPU/arch, compiler, ffmpeg/ffprobe and downloader versions).
- [ ] Publish the measured result in README/docs without using media the
  project does not have permission to process.
- [ ] Keep the benchmark out of CI (network-dependent, authorized input).

## P2.5 Verification and pass criteria

- [x] Fresh out-of-tree build configures/builds CLI without web
  dependencies; `cmake --install` to a temporary prefix works and the
  installed `yt2mp3 --version` prints `yt2mp3 1.0.0`.
- [x] Offline fixture demo converts to MP3/WAV/MP4 and probes cleanly
  (`sample.mp4` -> `output_sample.mp3`, ffprobe reports mp3 44100 Hz
  stereo, duration 3.056327 s).
- [x] CTest passes with `BUILD_API=OFF` (11/11) and `BUILD_API=ON`
  (12/12, including `http_lifecycle`); formatting dry-run passes with
  clang-format 18.
- [ ] README commands work verbatim from a clean checkout through the
  offline demo and tests. (Commands verified against the working tree;
  full fresh-clone check awaits the next commit.)
- [ ] `git status --short` is clean; no generated media or local binaries
  remain tracked. (Generated artifacts are now unstaged/ignored; working
  changes still need committing.)

## Owner input / external blockers

- **License:** resolved — MIT confirmed and added.
- **Benchmark input:** provide an authorized YouTube URL and a network
  environment where live download works (earlier live yt-dlp download was
  rejected by YouTube in this environment).
- **Release identity:** resolved — `v1.0.0`, source archives plus Linux
  x86_64 and macOS arm64 CLI archives + `SHA256SUMS`; API built from
  source. Release workflow: `.github/workflows/release.yml`.
- **macOS artifact:** produced by the `v*` release workflow on
  `macos-latest` (arm64, verified by the workflow).
