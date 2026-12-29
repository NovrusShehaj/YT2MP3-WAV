#!/bin/sh
# Generate the offline test fixture: a 3-second test-pattern video with a
# 440 Hz tone, plus a silent video with no audio track (the negative case
# for audio extraction). Needs ffmpeg on PATH. No network.
#
# Usage: tests/generate_fixture.sh <output-dir>
set -eu

OUT="${1:?usage: generate_fixture.sh <output-dir>}"
mkdir -p "$OUT"

# Test pattern + tone: h264 video, aac audio, 44.1 kHz.
ffmpeg -y -nostdin -hide_banner -loglevel error \
  -f lavfi -i "testsrc=size=320x240:rate=25:duration=3" \
  -f lavfi -i "sine=frequency=440:duration=3" \
  -c:v libx264 -preset veryfast -pix_fmt yuv420p \
  -c:a aac -b:a 128k -ar 44100 \
  "$OUT/sample.mp4"

# Negative case: video with no audio track at all.
ffmpeg -y -nostdin -hide_banner -loglevel error \
  -f lavfi -i "testsrc=size=320x240:rate=25:duration=2" \
  -c:v libx264 -preset veryfast -pix_fmt yuv420p -an \
  "$OUT/silent.mp4"

echo "wrote $OUT/sample.mp4 and $OUT/silent.mp4"
