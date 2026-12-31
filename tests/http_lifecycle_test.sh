#!/bin/sh
# HTTP lifecycle test for the loopback API. Needs a built yt2mp3-API binary,
# curl and python3 (for JSON field checks). Runs against local ports.
#
# Usage: tests/http_lifecycle_test.sh <path-to-yt2mp3-API> [port]
set -eu

RAW_BIN="${1:?usage: http_lifecycle_test.sh <yt2mp3-API> [port]}"
case "$RAW_BIN" in
    /*) BIN="$RAW_BIN" ;;
    *) BIN="$(pwd)/$RAW_BIN" ;;
esac
PORT="${2:-18099}"
TOKEN="test-token-$$"
PASS=0
FAIL=0
API_PIDS=""
WORK_DIRS=""
LAST_EXIT=""
ORIG_PWD="$(pwd)"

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

check_not_contains() {
    case "$2" in
        *"$3"*) FAIL=$((FAIL + 1)); echo "FAIL: $1 (unexpected: $3)" >&2 ;;
        *) PASS=$((PASS + 1)) ;;
    esac
}

json_field() {
    python3 -c 'import json, sys
try:
    value = json.load(sys.stdin)
except Exception:
    print("")
    sys.exit(0)
for part in sys.argv[1].split("."):
    if not isinstance(value, dict):
        print("")
        sys.exit(0)
    value = value.get(part)
    if value is None:
        print("")
        sys.exit(0)
print(value)' "$1"
}

cleanup() {
    for pid in $API_PIDS; do
        kill -TERM "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    done
    for dir in $WORK_DIRS; do
        rm -rf "$dir"
    done
}
trap cleanup EXIT INT TERM

# Shared stub tools. STUB_DELAY keeps jobs in flight long enough to observe
# the queued/running/saturation states without any real media work.
STUB_BIN="$(mktemp -d)"
WORK_DIRS="$WORK_DIRS $STUB_BIN"
cat > "$STUB_BIN/yt-dlp" <<'EOF'
#!/bin/sh
prev=""
out=""
for a in "$@"; do
    case "$a" in
        *FailJob0001*)
            echo 'stub download failure' >&2
            exit 1
            ;;
    esac
    if [ "$prev" = "-o" ]; then
        out="$a"
    fi
    prev="$a"
done
case "$out" in
    *'%(ext)s'*) out=$(printf '%s' "$out" | sed 's/%(ext)s/wav/') ;;
esac
sleep "${STUB_DELAY:-1}"
printf 'STUBMEDIA' > "$out"
exit 0
EOF
cat > "$STUB_BIN/ffmpeg" <<'EOF'
#!/bin/sh
sleep "${STUB_DELAY:-1}"
for a in "$@"; do
    last="$a"
done
printf 'STUBMEDIA' > "$last"
exit 0
EOF
cat > "$STUB_BIN/ffprobe" <<'EOF'
#!/bin/sh
for a in "$@"; do
    last="$a"
done
case "$last" in
    *.mp4) printf 'video,h264\naudio,aac\n' ;;
    *.wav) printf 'audio,pcm_s16le\n' ;;
    *) printf 'audio,mp3\n' ;;
esac
exit 0
EOF
chmod +x "$STUB_BIN/"*

start_api() {
    WORK_DIR="$1"
    PORT_NUM="$2"
    RETENTION="$3"
    DELAY="$4"
    mkdir -p "$WORK_DIR"
    WORK_DIRS="$WORK_DIRS $WORK_DIR"
    cd "$WORK_DIR"
    if [ -n "$RETENTION" ]; then
        PATH="$STUB_BIN:$PATH" \
            YT2MP3_API_TOKEN="$TOKEN" \
            YT2MP3_API_PORT="$PORT_NUM" \
            YT2MP3_API_RETENTION_MS="$RETENTION" \
            STUB_DELAY="$DELAY" \
            "$BIN" > "$WORK_DIR/api.log" 2>&1 &
    else
        PATH="$STUB_BIN:$PATH" \
            YT2MP3_API_TOKEN="$TOKEN" \
            YT2MP3_API_PORT="$PORT_NUM" \
            STUB_DELAY="$DELAY" \
            "$BIN" > "$WORK_DIR/api.log" 2>&1 &
    fi
    API_PID=$!
    API_PIDS="$API_PIDS $API_PID"
    cd "$ORIG_PWD"
    BASE="http://127.0.0.1:$PORT_NUM"
    ready=0
    for i in $(seq 1 100); do
        if curl -s -o /dev/null -m 1 "$BASE/v1/conversions" 2>/dev/null; then
            ready=1
            break
        fi
        if ! kill -0 "$API_PID" 2>/dev/null; then
            break
        fi
        sleep 0.1
    done
    if [ "$ready" != "1" ]; then
        echo "FAIL: API did not start on port $PORT_NUM; log:" >&2
        cat "$WORK_DIR/api.log" >&2
        exit 1
    fi
}

stop_api() {
    stop_pid="$1"
    kill -TERM "$stop_pid" 2>/dev/null || true
    if wait "$stop_pid" 2>/dev/null; then
        LAST_EXIT=0
    else
        LAST_EXIT=$?
    fi
}

post_job() {
    post_url="$1"
    post_format="$2"
    curl -s -X POST -H "$AUTH" -H "Content-Type: application/json" \
        -d "{\"url\":\"$post_url\",\"format\":\"$post_format\"}" \
        "$BASE/v1/conversions"
}

poll_terminal() {
    poll_job="$1"
    poll_body=""
    poll_status=""
    for poll_i in $(seq 1 150); do
        poll_body=$(curl -s -H "$AUTH" "$BASE/v1/jobs/$poll_job")
        poll_status=$(printf '%s' "$poll_body" | json_field status)
        case "$poll_status" in
            succeeded | failed) break ;;
        esac
        sleep 0.05
    done
}

# ---------------------------------------------------------------------------
# Server A: auth, routing, validation, running state, success, failed job,
# and shutdown during active work.
# ---------------------------------------------------------------------------
WORK_A="$(mktemp -d)"
start_api "$WORK_A" "$PORT" "" "1"
AUTH="Authorization: Bearer ${TOKEN}"

# --- unauthorized access ------------------------------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/v1/conversions")
check "no token -> 401" "$code" "401"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "Authorization: Bearer wrong" \
    "$BASE/v1/conversions")
check "wrong token -> 401" "$code" "401"

# --- GET must never launch a conversion --------------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/conversions?url=https://www.youtube.com/watch?v=EtOWvxs0AtQ&format=mp3")
check "GET /v1/conversions -> 405" "$code" "405"
check_not_contains "GET launched no conversion" "$(cat "$WORK_A/api.log")" \
    "stage=accepted"

# --- malformed JSON, content type, fields, size ------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    -H "Content-Type: application/json" -d '{not json' "$BASE/v1/conversions")
check "malformed JSON -> 400" "$code" "400"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    -H "Content-Type: text/plain" -d '{}' "$BASE/v1/conversions")
check "text/plain -> 415" "$code" "415"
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
BIG_BODY="$WORK_A/big.json"
python3 -c 'print("{\"url\":\"" + "a" * 70000 + "\",\"format\":\"mp3\"}")' \
    > "$BIG_BODY"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    -H "Content-Type: application/json" --data-binary @"$BIG_BODY" \
    "$BASE/v1/conversions")
check "oversized body -> 413" "$code" "413"

# --- unknown job -> 404 ------------------------------------------------
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/doesnotexist")
check "unknown job -> 404" "$code" "404"

# --- success path: POST -> 202, running status, poll, fetch result -----
body=$(post_job "https://www.youtube.com/watch?v=EtOWvxs0AtQ" "mp3")
job=$(printf '%s' "$body" | json_field jobId)
check_contains "202 body has jobId" "$body" '"jobId"'
if [ -z "$job" ]; then
    echo "FAIL: no jobId returned" >&2
    exit 1
fi
code=$(curl -s -o "$WORK_A/not_ready.json" -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/$job/result")
check "result before ready -> 404" "$code" "404"
check "result-not-ready error code" \
    "$(json_field error.code < "$WORK_A/not_ready.json")" "result_not_ready"

saw_running=0
status=""
for i in $(seq 1 100); do
    status_body=$(curl -s -H "$AUTH" "$BASE/v1/jobs/$job")
    status=$(printf '%s' "$status_body" | json_field status)
    if [ "$status" = "running" ]; then
        saw_running=1
    fi
    case "$status" in
        succeeded | failed) break ;;
    esac
    sleep 0.1
done
check "active download reports running" "$saw_running" "1"
check "job succeeds" "$status" "succeeded"
code=$(curl -s -o "$WORK_A/result.mp3" -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/$job/result")
check "result -> 200" "$code" "200"
check "result body is the converted file" "$(cat "$WORK_A/result.mp3")" \
    "STUBMEDIA"

# --- failed job: stub downloader rejects the marked URL -----------------
body=$(post_job "https://www.youtube.com/watch?v=FailJob0001" "mp3")
failed_job=$(printf '%s' "$body" | json_field jobId)
check_contains "failed job accepted" "$body" '"jobId"'
poll_terminal "$failed_job"
check "failed job status" "$poll_status" "failed"
check "failed job error code" "$(printf '%s' "$poll_body" |
    json_field error.code)" "conversion_failed"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/$failed_job/result")
check "failed job result -> 404" "$code" "404"
check_contains "failed job logged" "$(cat "$WORK_A/api.log")" "stage=failed"

# --- shutdown during work: kill while a job is actually running ---------
body=$(post_job "https://www.youtube.com/watch?v=EtOWvxs0AtQ&t=9" "mp4")
shutdown_job=$(printf '%s' "$body" | json_field jobId)
shutdown_running=0
for i in $(seq 1 100); do
    shutdown_status=$(curl -s -H "$AUTH" "$BASE/v1/jobs/$shutdown_job" |
        json_field status)
    if [ "$shutdown_status" = "running" ]; then
        shutdown_running=1
        break
    fi
    case "$shutdown_status" in
        succeeded | failed) break ;;
    esac
    sleep 0.1
done
check "shutdown test job started" "$shutdown_running" "1"
stop_api "$API_PID"
check "server exits 0 after SIGTERM during work" "$LAST_EXIT" "0"
log_a="$(cat "$WORK_A/api.log")"
check_contains "shutdown logged" "$log_a" "Shutting down"
check_contains "accepted job logged" "$log_a" "stage=accepted"
check_contains "running job logged" "$log_a" "stage=running"
check_contains "terminal job logged" "$log_a" "stage=succeeded"

# ---------------------------------------------------------------------------
# Server B: queue saturation (2 active + 8 waiting = 10 slots).
# ---------------------------------------------------------------------------
WORK_B="$(mktemp -d)"
start_api "$WORK_B" "$((PORT + 1))" "" "1"
AUTH="Authorization: Bearer ${TOKEN}"
accepted=0
rejected=0
last_code=""
i=1
while [ "$i" -le 11 ]; do
    job_id=$(printf 'Sat%08d' "$i")
    body=$(curl -s -o "$WORK_B/post_$i.json" -w '%{http_code}' -X POST \
        -H "$AUTH" -H "Content-Type: application/json" \
        -d "{\"url\":\"https://www.youtube.com/watch?v=${job_id}\",\"format\":\"mp3\"}" \
        "$BASE/v1/conversions")
    case "$body" in
        202) accepted=$((accepted + 1)) ;;
        429) rejected=$((rejected + 1)) ;;
    esac
    last_code="$body"
    i=$((i + 1))
done
check "saturation accepts 10 jobs" "$accepted" "10"
check "saturation rejects overflow" "$rejected" "1"
check "11th request -> 429" "$last_code" "429"
check "saturation error code" "$(json_field error.code < "$WORK_B/post_11.json")" \
    "queue_full"
stop_api "$API_PID"
check "saturation server exits 0" "$LAST_EXIT" "0"

# ---------------------------------------------------------------------------
# Server C: expiry is reaped on a timer (no lookup needed to clean files).
# ---------------------------------------------------------------------------
WORK_C="$(mktemp -d)"
start_api "$WORK_C" "$((PORT + 2))" "500" "1"
AUTH="Authorization: Bearer ${TOKEN}"
body=$(post_job "https://www.youtube.com/watch?v=ExpireJob01" "mp3")
expire_job=$(printf '%s' "$body" | json_field jobId)
check_contains "expiry job accepted" "$body" '"jobId"'
poll_terminal "$expire_job"
check "expiry job succeeds" "$poll_status" "succeeded"
expired_file="$WORK_C/output_ExpireJob01.mp3"
if [ -e "$expired_file" ]; then
    check "result file exists before expiry" "present" "present"
else
    check "result file exists before expiry" "missing" "present"
fi
# Wait past retention + sweep without making any HTTP lookup.
sleep 1.2
if [ -e "$expired_file" ]; then
    check "idle reaper removes expired result file" "still-present" "removed"
else
    check "idle reaper removes expired result file" "removed" "removed"
fi
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/$expire_job")
check "expired job status -> 404" "$code" "404"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/$expire_job/result")
check "expired job result -> 404" "$code" "404"
stop_api "$API_PID"
check "expiry server exits 0" "$LAST_EXIT" "0"

# ---------------------------------------------------------------------------
# Server D: the 64-record cap is enforced at admission (oldest finished
# record and its result file are evicted when the 65th record is created).
# ---------------------------------------------------------------------------
WORK_D="$(mktemp -d)"
start_api "$WORK_D" "$((PORT + 3))" "60000" "0"
AUTH="Authorization: Bearer ${TOKEN}"
first_job=""
last_job=""
i=1
while [ "$i" -le 65 ]; do
    job_id=$(printf 'Cap%08d' "$i")
    body=$(post_job "https://www.youtube.com/watch?v=${job_id}" "mp3")
    current_job=$(printf '%s' "$body" | json_field jobId)
    if [ "$i" -eq 1 ]; then
        first_job="$current_job"
    fi
    last_job="$current_job"
    poll_terminal "$current_job"
    if [ "$poll_status" != "succeeded" ]; then
        echo "FAIL: admission-cap job $i did not succeed ($poll_status): $poll_body" >&2
        FAIL=$((FAIL + 1))
        break
    fi
    i=$((i + 1))
done
check_len=$(printf '%s' "$body" | json_field jobId | wc -c | tr -d ' ')
check "65th record creation succeeds" "$check_len" "33"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/$first_job")
check "oldest record evicted at admission -> 404" "$code" "404"
if [ -e "$WORK_D/output_Cap00000001.mp3" ]; then
    check "evicted result file removed" "still-present" "removed"
else
    check "evicted result file removed" "removed" "removed"
fi
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$AUTH" \
    "$BASE/v1/jobs/$last_job")
check "newest record retained under cap" "$code" "200"
stop_api "$API_PID"
check "admission-cap server exits 0" "$LAST_EXIT" "0"

echo "http_lifecycle: ${PASS} checks, ${FAIL} failures"
[ "$FAIL" -eq 0 ]
