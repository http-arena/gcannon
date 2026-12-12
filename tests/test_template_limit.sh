#!/usr/bin/env bash
#
# The template limit: gcannon loads at most MAX_TEMPLATES (65536) templates,
# from --raw's list or --raw-dir's directory, and refuses more rather than
# run with some of them.
#
# The limit used to be 64: worker_stats_t indexed its per-template counters
# by template, in arrays of 64, so a 65th template wrote past them into the
# adjacent tpl_latency pointer - a segfault rather than an error message.
# Those counters are now kept for 64 templates at most, and a connection on
# any template past them counts into one spare slot, so the limit is what a
# directory of templates needs, not what the arrays hold. A list that long
# can't be passed to --raw (one argument is at most 128 KB), so the limit is
# checked through --raw-dir.
#
# Run: make test-integration (or run this script directly)

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$HERE")"
GCANNON="${GCANNON:-$ROOT/gcannon}"

MAX_TEMPLATES=65536   # keep in sync with include/constants.h

if [[ ! -x "$GCANNON" ]]; then
    echo "error: $GCANNON not built — run 'make' first" >&2
    exit 2
fi

# 65,537 small files: on tmpfs when there is one, rather than the disk
if [[ -d /dev/shm && -w /dev/shm ]]; then TMP="$(mktemp -d -p /dev/shm)"; else TMP="$(mktemp -d)"; fi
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

# make_dir <n>: a directory of n raw request templates; echoes its path
make_dir() {
    local n="$1" dir="$TMP/tpl$1"
    python3 -I - "$dir" "$n" <<'EOF'
import os, sys
d, n = sys.argv[1], int(sys.argv[2])
os.makedirs(d, exist_ok=True)
for i in range(n):
    with open(os.path.join(d, "t%06d.raw" % i), "wb") as f:
        f.write(b"GET /t%d HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n" % i)
EOF
    echo "$dir"
}

start_server() {
    python3 "$HERE/chunked_server.py" --mode whole \
            >"$TMP/srv.out" 2>"$TMP/srv.err" &
    echo $! >>"$PIDFILE"
    local _
    for _ in $(seq 1 100); do
        grep -q '^PORT ' "$TMP/srv.out" 2>/dev/null && break
        sleep 0.05
    done
    awk '/^PORT /{print $2; exit}' "$TMP/srv.out"
}

echo
echo "gcannon template limit (MAX_TEMPLATES = $MAX_TEMPLATES)"
echo

# ── over the limit: must be refused, not a segfault ──────────────────
over=$(( MAX_TEMPLATES + 1 ))
dir="$(make_dir "$over")"
out="$("$GCANNON" "http://127.0.0.1:1/" --raw-dir "$dir" -c 4 -t 1 -d 1s 2>&1)"
rc=$?
rm -rf "$dir"

if (( rc >= 128 )); then
    printf '    FAIL  %-22s died from signal %d (exit %d)\n' \
           "$over templates" $(( rc - 128 )) "$rc"
    failures=$((failures + 1))
elif (( rc == 0 )); then
    printf '    FAIL  %-22s accepted, expected rejection\n' "$over templates"
    failures=$((failures + 1))
elif ! grep -qF "holds more than $MAX_TEMPLATES templates" <<<"$out"; then
    printf '    FAIL  %-22s exit %d but not the limit\x27s message: %s\n' "$over templates" "$rc" "$(head -1 <<<"$out")"
    failures=$((failures + 1))
else
    printf '    ok    %-22s %s\n' "$over templates" "$(head -1 <<<"$out" | sed "s#$TMP#TMP#")"
fi

# ── zero templates: strtok_r skips empty fields, so these load nothing
#    and num_templates becomes a zero divisor in start_connect ─────────
for empty_arg in "" "," ",,,"; do
    out="$("$GCANNON" "http://127.0.0.1:1/" --raw "$empty_arg" -c 4 -t 1 -d 1s 2>&1)"
    rc=$?
    label="--raw '$empty_arg'"

    if (( rc >= 128 )); then
        printf '    FAIL  %-22s died from signal %d (exit %d)\n' \
               "$label" $(( rc - 128 )) "$rc"
        failures=$((failures + 1))
    elif (( rc == 0 )); then
        printf '    FAIL  %-22s accepted, expected rejection\n' "$label"
        failures=$((failures + 1))
    elif ! grep -qi 'error' <<<"$out"; then
        printf '    FAIL  %-22s exit %d but no error message\n' "$label" "$rc"
        failures=$((failures + 1))
    else
        printf '    ok    %-22s %s\n' "$label" "$(head -1 <<<"$out")"
    fi
done

# ── exactly at the limit: must still work, every connection counting
#    into the spare slot past the 64 templates that keep counters ─────────
port="$(start_server)"
if [[ -z "$port" ]]; then
    echo "    FAIL  test server never started"
    failures=$((failures + 1))
else
    dir="$(make_dir "$MAX_TEMPLATES")"
    out="$(HOME="$TMP" "$GCANNON" "http://127.0.0.1:$port/" --raw-dir "$dir" \
              -c 256 -t 2 -d 2s 2>&1)"
    rc=$?

    if (( rc >= 128 )); then
        printf '    FAIL  %-22s died from signal %d\n' \
               "$MAX_TEMPLATES templates" $(( rc - 128 ))
        failures=$((failures + 1))
    elif ! grep -q "Templates: *$MAX_TEMPLATES" <<<"$out" || ! grep -qE "[1-9][0-9]* responses" <<<"$out"; then
        printf '    FAIL  %-22s rejected or idle at the limit\n' "$MAX_TEMPLATES templates"
        printf '          %s\n' "$(head -1 <<<"$out")"
        failures=$((failures + 1))
    else
        printf '    ok    %-22s %s\n' "$MAX_TEMPLATES templates" "$(grep -E 'requests in' <<<"$out" | sed 's/^ *//')"
    fi
fi

echo
if (( failures )); then
    echo "$failures check(s) failed"
    echo
    exit 1
fi
echo "all checks passed"
echo
