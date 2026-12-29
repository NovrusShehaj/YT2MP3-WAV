#!/bin/sh
# HTTP lifecycle test for the loopback API. Needs a built yt2mp3-API binary,
# curl and python3 (for JSON field checks). Runs against a local port.
#
# Usage: tests/http_lifecycle_test.sh <path-to-yt2mp3-API> [port]
set -eu

BIN="${1:?usage: http_lifecycle_test.sh <yt2mp3-API> [port]}"
PORT="${2:-18099}"
BASE="http://127.0.0.1:${PORT}"
TOKEN="test-token-$$"
PASS=0
FAIL=0

check() {
    if [ "$2" = "$3" ]; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        echo "FAIL: $1 (got '$2', want '$3')" >&2
    fi
}

check_contains() {
    case "$2" in
        *"$3"*) PASS=$((PASS + 1)) ;;
        *) FAIL=$((FAIL + 1)); echo "FAIL: $1 (output: $2)" >&2 ;;
    esac
}

json_field() {
    python3 -c 'import json,sys; print(json.load(sys.stdin).get(sys.argv[1], ""))' "$1"
}

# Start a slow stub tool so jobs stay in flight long enough to observe.
WORK=$(mktemp -d)
mkdir -p "$WORK/bin"
cat > "$WORK/bin/yt-dlp" <<'EOF'
#!/bin/sh
prev=""; out=""
for a in "$@"; do if [ "$prev" = "-o" ]; then out="$a"; fi; prev="$a"; done
case "$out" in *'%(ext)s'*) out=$(printf '%s' "$out" | sed 's/%(ext)s/wav/');; esac
sleep 1
printf 'STUBMEDIA' > "$out"
exit 0
EOF
cat > "$WORK/bin/ffmpeg" <<'EOF'
#!/bin/sh
sleep 1
for a in "$@"; do last="$a"; done
printf 'STUBMEDIA' > "$last"
exit 0
EOF
cat > "$WORK/bin/ffprobe" <<'EOF'
#!/bin/sh
printf 'audio\n'
exit 0
EOF
chmod +x "$WORK/bin/"*

cd "$WORK"
PATH="$WORK/bin:$PATH" YT2MP3_API_TOKEN="$TOKEN" YT2MP3_API_PORT="$PORT" "$BIN" > "$WORK/api.log" 2>&1 &
API_PID=$!
trap 'kill -TERM "$API_PID" 2>/dev/null || true; wait "$API_PID" 2>/dev/null || true; rm -rf "$WORK"' EXIT

# Wait for the listener.
ready=0
for i in $(seq 1 50); do
    if curl -s -o /dev/null -m 1 "$BASE/v1/conversions" 2>/dev/null; then
        ready=1
        break
    fi
    sleep 0.1
done
if [ "$ready" != "1" ]; then
    echo "FAIL: API did not start; log:" >&2
    cat "$WORK/api.log" >&2
    exit 1
fi

# --- unauthorized access ------------------------------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/v1/conversions")
check "no token -> 401" "$code" "401"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "Authorization: Bearer wrong" \
    "$BASE/v1/conversions")
check "wrong token -> 401" "$code" "401"

AUTH="Authorization: Bearer ${TOKEN}"

# --- GET must never launch a conversion --------------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/conversions?url=https://www.youtube.com/watch?v=EtOWvxs0AtQ&format=mp3")
check "GET /v1/conversions -> 405" "$code" "405"

# --- malformed JSON ----------------------------------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    -H "Content-Type: application/json" -d '{not json' "$BASE/v1/conversions")
check "malformed JSON -> 400" "$code" "400"

# --- unsupported content type ------------------------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    -H "Content-Type: text/plain" -d '{}' "$BASE/v1/conversions")
check "text/plain -> 415" "$code" "415"

# --- invalid fields ----------------------------------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    -H "Content-Type: application/json" -d '{"url":"notaurl","format":"mp3"}' \
    "$BASE/v1/conversions")
check "invalid url -> 400" "$code" "400"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    -H "Content-Type: application/json" \
    -d '{"url":"https://www.youtube.com/watch?v=EtOWvxs0AtQ","format":"ogg"}' \
    "$BASE/v1/conversions")
check "invalid format -> 400" "$code" "400"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    -H "Content-Type: application/json" \
    -d '{"url":"/etc/passwd","format":"mp3"}' "$BASE/v1/conversions")
check "local path rejected -> 400" "$code" "400"

# --- unknown job -> 404 ------------------------------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/doesnotexist")
check "unknown job -> 404" "$code" "404"

# --- success path: POST -> 202, poll, fetch result ---------------------
body=$(curl -s -X POST -H "$AUTH" -H "Content-Type: application/json" \
    -d '{"url":"https://www.youtube.com/watch?v=EtOWvxs0AtQ","format":"mp3"}' \
    "$BASE/v1/conversions")
job=$(printf '%s' "$body" | json_field jobId)
check_contains "202 body has jobId" "$body" '"jobId"'
if [ -z "$job" ]; then
    echo "FAIL: no jobId returned" >&2
    exit 1
fi
# Poll until terminal (bounded).
status=""
for i in $(seq 1 100); do
    status=$(curl -s -H "$AUTH" "$BASE/v1/jobs/$job" | json_field status)
    case "$status" in succeeded|failed) break ;; esac
    sleep 0.2
done
check "job succeeds" "$status" "succeeded"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" "$BASE/v1/jobs/$job/result")
check "result -> 200" "$code" "200"

# --- failed job: bad format is rejected at validation; a failed job
# happens when the downloader fails. Use a separate stub that exits 1.
# (Covered by the queue/unit tests; here check result-not-ready on a
# queued job.)
body=$(curl -s -X POST -H "$AUTH" -H "Content-Type: application/json" \
    -d '{"url":"https://youtu.be/EtOWvxs0AtQ","format":"wav"}' \
    "$BASE/v1/conversions")
job2=$(printf '%s' "$body" | json_field jobId)
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/$job2/result")
check "result before ready -> 404" "$code" "404"
for i in $(seq 1 100); do
    status=$(curl -s -H "$AUTH" "$BASE/v1/jobs/$job2" | json_field status)
    case "$status" in succeeded|failed) break ;; esac
    sleep 0.2
done
check "second job succeeds" "$status" "succeeded"

# --- shutdown during work: start a job, kill the server, expect exit ---
body=$(curl -s -X POST -H "$AUTH" -H "Content-Type: application/json" \
    -d '{"url":"https://www.youtube.com/watch?v=EtOWvxs0AtQ&t=9","format":"mp4"}' \
    "$BASE/v1/conversions")
kill -TERM "$API_PID" 2>/dev/null || true
wait "$API_PID" 2>/dev/null || true
check_contains "shutdown logged" "$(cat "$WORK/api.log")" "Shutting down"
check_contains "accepted job logged" "$(cat "$WORK/api.log")" "stage=accepted"
check_contains "terminal job logged" "$(cat "$WORK/api.log")" "stage=succeeded"

echo "http_lifecycle: ${PASS} checks, ${FAIL} failures"
[ "$FAIL" -eq 0 ]
