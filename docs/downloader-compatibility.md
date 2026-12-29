# Downloader compatibility

The service talks to a single `DownloaderAdapter` (`YtDlpAdapter` in
`src/yt2mp3_core.cpp`). It prefers `yt-dlp` on `PATH` and falls back to
`youtube-dl`; both are resolved once at startup and invoked without a shell.

## Adapter flags

Audio-only outputs (`mp3`, `wav`):

```
--no-playlist --no-progress --no-warnings --retries 3 --no-color \
--no-overwrites --no-part --extract-audio --audio-format wav \
--audio-quality 0 -o <workspace>/input.%(ext)s <canonical-url>
```

Full-video output (`mp4`):

```
--no-playlist --no-progress --no-warnings --retries 3 --no-color \
--no-overwrites --no-part \
-f 'bestvideo[ext=mp4]+bestaudio[ext=m4a]/best[ext=mp4]/best' \
-o <workspace>/input.%(ext)s <canonical-url>
```

The adapter locates the actual produced `input.*` file rather than
assuming an extension.

## Tested versions and method

Verified 2026-12-29 with
`sh tests/downloader_compat_smoke.sh <yt-dlp-path> <youtube-dl-path>`.
The script generates an owned 3-second H.264/AAC fixture, serves it over
loopback HTTP, and runs each real downloader executable with the exact
flags above (no external network or YouTube extraction):

| Tool | Version | Audio -> `input.wav` | Video -> `input.mp4` |
| --- | --- | --- | --- |
| `yt-dlp` | 2024.04.09 | produced WAV (`pcm_s16le`) | produced MP4 (`h264` + `aac`) |
| `youtube-dl` | 2021.12.17 | produced WAV (`pcm_s16le`) | produced MP4 (`h264` + `aac`) |

All flags used by the adapter are accepted by both versions.

## Live YouTube check

Live extraction with either tool depends on the current state of YouTube
and the tool version (newer `yt-dlp` releases are recommended; the
`youtube-dl` release above is unmaintained). The repository therefore
keeps live checks opt-in and out of CI:

```sh
YT2MP3_BIN=build/yt2mp3 sh tests/live_downloader_smoke.sh <authorized-url>
```

Use only media you own or have permission to process. A live
`youtube-dl` versus `yt-dlp` comparison on an authorized URL still needs
to be run on a machine/network where live extraction is available; the
offline flag/output compatibility is verified as above.
