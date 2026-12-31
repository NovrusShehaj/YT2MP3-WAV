#!/bin/sh
# Offline downloader compatibility smoke test. Runs the exact adapter flags
# with real downloader executables against an authorized local fixture
# served over loopback HTTP (no external network, no YouTube). Opt-in; CI
# uses the fake runner instead.
#
# Usage: tests/downloader_compat_smoke.sh [downloader ...]
# Defaults to every yt-dlp/youtube-dl found on PATH.
# Requires ffmpeg, ffprobe and python3 on PATH.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
SERVER_PID=""

cleanup() {
    if [ -n "$SERVER_PID" ]; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

sh "$ROOT/tests/generate_fixture.sh" "$TMP/fixture" >/dev/null
PORT="$(python3 -c 'import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()')"
python3 -m http.server "$PORT" --bind 127.0.0.1 --directory "$TMP/fixture" \
    > "$TMP/server.log" 2>&1 &
SERVER_PID=$!
ready=0
for i in $(seq 1 50); do
    if python3 -c "import socket
s = socket.create_connection(('127.0.0.1', $PORT), timeout=0.2)
s.close()" 2>/dev/null; then
        ready=1
        break
    fi
    sleep 0.1
done
if [ "$ready" != "1" ]; then
    echo "FAIL: local fixture server did not start" >&2
    exit 1
fi
URL="http://127.0.0.1:$PORT/sample.mp4"

if [ "$#" -gt 0 ]; then
    DOWNLOADERS="$*"
else
    DOWNLOADERS=""
    if command -v yt-dlp >/dev/null 2>&1; then
        DOWNLOADERS="$DOWNLOADERS yt-dlp"
    fi
    if command -v youtube-dl >/dev/null 2>&1; then
        DOWNLOADERS="$DOWNLOADERS youtube-dl"
    fi
fi
if [ -z "$DOWNLOADERS" ]; then
    echo "SKIP: no yt-dlp or youtube-dl found"
    exit 0
fi

TESTED=0
FAILED=0
for DL in $DOWNLOADERS; do
    if ! command -v "$DL" >/dev/null 2>&1 && [ ! -x "$DL" ]; then
        echo "SKIP: $DL not found"
        continue
    fi
    TESTED=$((TESTED + 1))
    WORK="$TMP/tool-$TESTED"
    mkdir -p "$WORK/audio" "$WORK/video"
    echo "Checking $DL ..."

    # Same flags as YtDlpAdapter::buildArgs for audio-only formats.
    if ! "$DL" --no-playlist --no-progress --no-warnings --retries 3 \
        --no-color --no-overwrites --no-part --extract-audio \
        --audio-format wav --audio-quality 0 \
        -o "$WORK/audio/input.%(ext)s" "$URL" \
        > "$WORK/audio.log" 2>&1; then
        echo "FAIL: $DL audio path failed" >&2
        cat "$WORK/audio.log" >&2
        FAILED=$((FAILED + 1))
    elif [ ! -f "$WORK/audio/input.wav" ]; then
        echo "FAIL: $DL did not produce input.wav" >&2
        ls -la "$WORK/audio" >&2
        FAILED=$((FAILED + 1))
    else
        PROBE="$(ffprobe -v error -show_entries stream=codec_type,codec_name \
            -of default=nw=1 "$WORK/audio/input.wav")"
        if printf '%s\n' "$PROBE" | grep -q '^codec_type=audio$' &&
            printf '%s\n' "$PROBE" | grep -q '^codec_name=pcm_s16le$' &&
            ! printf '%s\n' "$PROBE" | grep -q '^codec_type=video$'; then
            echo "  audio -> input.wav (pcm_s16le)"
        else
            echo "FAIL: $DL audio output has unexpected streams: $PROBE" >&2
            FAILED=$((FAILED + 1))
        fi
    fi

    # Same flags as YtDlpAdapter::buildArgs for full-video MP4.
    if ! "$DL" --no-playlist --no-progress --no-warnings --retries 3 \
        --no-color --no-overwrites --no-part \
        -f 'bestvideo[ext=mp4]+bestaudio[ext=m4a]/best[ext=mp4]/best' \
        -o "$WORK/video/input.%(ext)s" "$URL" \
        > "$WORK/video.log" 2>&1; then
        echo "FAIL: $DL video path failed" >&2
        cat "$WORK/video.log" >&2
        FAILED=$((FAILED + 1))
    elif [ ! -f "$WORK/video/input.mp4" ]; then
        echo "FAIL: $DL did not produce input.mp4" >&2
        ls -la "$WORK/video" >&2
        FAILED=$((FAILED + 1))
    else
        PROBE="$(ffprobe -v error -show_entries stream=codec_type,codec_name \
            -of default=nw=1 "$WORK/video/input.mp4")"
        if printf '%s\n' "$PROBE" | grep -q '^codec_type=video$' &&
            printf '%s\n' "$PROBE" | grep -q '^codec_name=h264$' &&
            printf '%s\n' "$PROBE" | grep -q '^codec_type=audio$' &&
            printf '%s\n' "$PROBE" | grep -q '^codec_name=aac$'; then
            echo "  video -> input.mp4 (h264+aac)"
        else
            echo "FAIL: $DL video output has unexpected streams: $PROBE" >&2
            FAILED=$((FAILED + 1))
        fi
    fi
done

if [ "$TESTED" -eq 0 ]; then
    echo "SKIP: none of the requested downloaders are installed"
    exit 0
fi
echo "downloader_compat: $TESTED downloader(s), $FAILED failure(s)"
[ "$FAILED" -eq 0 ]
