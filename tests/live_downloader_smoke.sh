#!/bin/sh
# Opt-in live downloader smoke test. Never part of CI and never run in pull
# requests. Uses a YouTube URL you own or have permission to process.
#
# Usage: tests/live_downloader_smoke.sh <youtube-url> [output-dir]
# Requires: a built CLI at $YT2MP3_BIN or build/yt2mp3, ffmpeg, ffprobe,
# and yt-dlp and/or youtube-dl on PATH. The URL is passed to the CLI, which
# resolves yt-dlp first and falls back to youtube-dl.
set -eu

URL="${1:?usage: live_downloader_smoke.sh <youtube-url> [output-dir]}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${YT2MP3_BIN:-$ROOT/build/yt2mp3}"
OUT="${2:-$(mktemp -d)}"

if [ ! -x "$BIN" ]; then
    echo "FAIL: CLI not found at $BIN (build first or set YT2MP3_BIN)" >&2
    exit 1
fi
if ! command -v yt-dlp >/dev/null 2>&1 &&
    ! command -v youtube-dl >/dev/null 2>&1; then
    echo "SKIP: neither yt-dlp nor youtube-dl is on PATH"
    exit 0
fi

WORK="$(mktemp -d)"
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT INT TERM

echo "Using URL: $URL"
echo "Output:    $OUT"
for format in mp3 wav mp4; do
    echo "Converting $format ..."
    if ! "$BIN" "$URL" --format "$format" --output-dir "$OUT"; then
        echo "FAIL: live conversion to $format failed" >&2
        exit 1
    fi
done
echo "live_downloader_smoke: ok (check $OUT with ffprobe)"
