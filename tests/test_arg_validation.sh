#!/usr/bin/env bash
#
# Invalid CLI arguments must be rejected with a clear message before anything
# derives from them.
#
# -t 0 in particular used to reach `num_connections / num_threads` and kill the
# process with SIGFPE (exit 136), which reads like a gcannon crash rather than a
# typo in the command line.
#
# Run: make test-integration (or run this script directly)

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$HERE")"
GCANNON="${GCANNON:-$ROOT/gcannon}"

# Never connected to — validation must reject before host resolution.
DEAD_URL="http://127.0.0.1:1/"

if [[ ! -x "$GCANNON" ]]; then
    echo "error: $GCANNON not built — run 'make' first" >&2
    exit 2
fi

TMP="$(mktemp -d)"
PIDFILE="$TMP/pids"
: >"$PIDFILE"
cleanup() {
    while read -r pid; do
        [[ -n "$pid" ]] && kill "$pid" 2>/dev/null
    done <"$PIDFILE"
    wait 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

failures=0

# An invalid flag combination: must exit non-zero, must not die from a signal,
# and must say something on stderr.
expect_rejected() {
    local desc="$1"; shift
    local out rc
    out="$("$GCANNON" "$@" 2>&1)"; rc=$?

    if (( rc >= 128 )); then
        printf '    FAIL  %-26s died from signal %d (exit %d)\n' \
               "$desc" $(( rc - 128 )) "$rc"
        failures=$((failures + 1))
    elif (( rc == 0 )); then
        printf '    FAIL  %-26s accepted, expected rejection\n' "$desc"
        failures=$((failures + 1))
    elif ! grep -qi 'error' <<<"$out"; then
        printf '    FAIL  %-26s exit %d but no error message\n' "$desc" "$rc"
        failures=$((failures + 1))
    else
        printf '    ok    %-26s %s\n' "$desc" "$(head -1 <<<"$out")"
    fi
}

# The same, and the message must say why: it holds this text.
expect_refused() {
    local desc="$1" want="$2"; shift 2
    local out rc
    out="$("$GCANNON" "$@" 2>&1)"; rc=$?

    if (( rc == 0 || rc >= 128 )); then
        printf '    FAIL  %-26s exit %d, expected a refusal\n' "$desc" "$rc"
        failures=$((failures + 1))
    elif ! grep -qF -- "$want" <<<"$out"; then
        printf '    FAIL  %-26s no "%s" in: %s\n' "$desc" "$want" "$(head -1 <<<"$out")"
        failures=$((failures + 1))
    else
        printf '    ok    %-26s %s\n' "$desc" "$(head -1 <<<"$out")"
    fi
}

# Guard against over-rejecting: a sane command line must still start a run.
expect_accepted() {
    local desc="$1"; shift
    local out rc port

    python3 "$HERE/chunked_server.py" --mode whole \
            >"$TMP/srv.out" 2>"$TMP/srv.err" &
    echo $! >>"$PIDFILE"
    for _ in $(seq 1 100); do
        grep -q '^PORT ' "$TMP/srv.out" 2>/dev/null && break
        sleep 0.05
    done
    port="$(awk '/^PORT /{print $2; exit}' "$TMP/srv.out")"
    if [[ -z "$port" ]]; then
        printf '    FAIL  %-26s test server never started\n' "$desc"
        failures=$((failures + 1))
        return
    fi

    out="$("$GCANNON" "http://127.0.0.1:$port/" "$@" 2>&1)"; rc=$?

    if (( rc >= 128 )); then
        printf '    FAIL  %-26s died from signal %d\n' "$desc" $(( rc - 128 ))
        failures=$((failures + 1))
    elif ! grep -q 'Threads:' <<<"$out"; then
        printf '    FAIL  %-26s rejected a valid command line\n' "$desc"
        printf '          %s\n' "$(head -1 <<<"$out")"
        failures=$((failures + 1))
    else
        printf '    ok    %-26s ran to completion\n' "$desc"
    fi
}

echo
echo "gcannon CLI argument validation"
echo

expect_rejected "-t 0"          "$DEAD_URL" -c 4 -t 0  -d 1s
expect_rejected "-t negative"   "$DEAD_URL" -c 4 -t -1 -d 1s
expect_rejected "-c 0"          "$DEAD_URL" -c 0 -t 1  -d 1s
expect_rejected "-c negative"   "$DEAD_URL" -c -8 -t 1 -d 1s
expect_rejected "-p 0"          "$DEAD_URL" -c 4 -t 1  -d 1s -p 0
expect_rejected "-d 0"          "$DEAD_URL" -c 4 -t 1  -d 0
expect_rejected "-d unparseable" "$DEAD_URL" -c 4 -t 1 -d abc
expect_rejected "-r negative"   "$DEAD_URL" -c 4 -t 1  -d 1s -r -3
expect_rejected "fewer conns than threads" "$DEAD_URL" -c 2 -t 4 -d 1s

expect_accepted "valid run" -c 4 -t 2 -d 1s

# --raw and --raw-dir: a file that can't be a template is refused before it is
# read; --raw-dir lists regular files only, and refuses an empty one
mkdir "$TMP/raw"
: >"$TMP/raw/empty.raw"
R=(-c 4 -t 1 -d 1s)
expect_refused "--raw a directory"           "'$TMP/raw' is not a regular file" "$DEAD_URL" "${R[@]}" --raw "$TMP/raw"
expect_refused "--raw a pipe"                "is not a regular file" "$DEAD_URL" "${R[@]}" --raw <(printf 'GET / HTTP/1.1\r\n\r\n')
expect_refused "--raw an empty file"         "'$TMP/raw/empty.raw' is empty" "$DEAD_URL" "${R[@]}" --raw "$TMP/raw/empty.raw"
expect_refused "--raw-dir, an empty file"    "'$TMP/raw/empty.raw' is empty" "$DEAD_URL" "${R[@]}" --raw-dir "$TMP/raw"

# --session-rate: what it refuses, and what it needs
S=(--session-rate 100 --session-requests 5)
C="cannot be combined with"
expect_refused "sessions with --rate"        "$C --rate"          "$DEAD_URL" -c 8 -d 1s "${S[@]}" --rate 100
expect_refused "sessions with -r"            "$C -r"              "$DEAD_URL" -c 8 -d 1s "${S[@]}" -r 5
expect_refused "sessions with -p 2"          "needs -p 1"         "$DEAD_URL" -c 8 -d 1s "${S[@]}" -p 2
expect_refused "sessions with --ws"          "$C --ws"            "$DEAD_URL" -c 8 -d 1s "${S[@]}" --ws
expect_refused "sessions with --ramp"        "$C --ramp"          "$DEAD_URL" -c 8 -d 1s "${S[@]}" --ramp 2
expect_refused "sessions with --ramp-step"   "$C --ramp-step"     "$DEAD_URL" -c 8 -d 1s "${S[@]}" --ramp-step x2
expect_refused "sessions with --skew"        "$C --skew"          "$DEAD_URL" -c 8 -d 1s "${S[@]}" --skew 50%
expect_refused "sessions with --skew-keep"   "$C --skew-keep"     "$DEAD_URL" -c 8 -d 1s "${S[@]}" --skew-keep 2
expect_refused "sessions with --connect-limit" "$C --connect-limit" "$DEAD_URL" -c 8 -d 1s "${S[@]}" --connect-limit 4
expect_refused "sessions with --warmup-max"  "$C --warmup-max"    "$DEAD_URL" -c 8 -d 1s "${S[@]}" --warmup-max 5s
expect_refused "sessions, no requests"       "needs --session-requests" "$DEAD_URL" -c 8 -d 1s --session-rate 100
expect_refused "requests alone"              "--session-requests needs --session-rate" "$DEAD_URL" -c 8 -d 1s --session-requests 5
expect_refused "think alone"                 "--session-think needs --session-rate" "$DEAD_URL" -c 8 -d 1s --session-think 10ms
expect_refused "mix alone"                   "--session-mix needs --session-rate" "$DEAD_URL" -c 8 -d 1s --session-mix 1,2
expect_refused "session rate 0"              "--session-rate takes" "$DEAD_URL" -c 8 -d 1s --session-rate 0 --session-requests 5
expect_refused "session rate gap"            "--session-rate takes" "$DEAD_URL" -c 8 -d 1s --session-rate 10,,20 --session-requests 5
expect_refused "requests backwards"          "--session-requests takes" "$DEAD_URL" -c 8 -d 1s --session-rate 10 --session-requests 9-1:5
expect_refused "requests weight 0"           "--session-requests takes" "$DEAD_URL" -c 8 -d 1s --session-rate 10 --session-requests 5:0
expect_refused "think with no unit"          "--session-think takes" "$DEAD_URL" -c 8 -d 1s "${S[@]}" --session-think 10
expect_refused "think, space after :"       "--session-think takes" "$DEAD_URL" -c 8 -d 1s "${S[@]}" --session-think "10ms: 50"
expect_refused "requests, space after :"    "--session-requests takes" "$DEAD_URL" -c 8 -d 1s --session-rate 10 --session-requests "5: 1"
expect_refused "mix for 2 of 1 templates"    "2 weights for 1 template" "$DEAD_URL" -c 8 -d 1s "${S[@]}" --session-mix 1,2
expect_refused "sessions p99 of 5s"          "under 5s"           "$DEAD_URL" -c 8 -d 1s "${S[@]}" --ramp-p99 5s
expect_accepted "valid session run" -c 4 -t 2 -d 1s --session-rate 20 --session-requests 1-3 --session-think 0ms

echo
if (( failures )); then
    echo "$failures check(s) failed"
    echo
    exit 1
fi
echo "all checks passed"
echo
