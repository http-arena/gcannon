#!/usr/bin/env bash
#
# --ramp-p99: grow the fleet a step at a time until p99 goes over a threshold.
# ramp_server.py --service-ms answers one request at a time, so N connections
# wait about N * S each and the ramp has a known place to stop.
#
#   knee           2 ms per request, 12 ms threshold: 1, 2 and 4 connections
#                  pass, 8 fails, is measured again, and the ramp stops; the
#                  results are the 4-connection step's
#   ceiling        every step passes up to -c, in +2 steps over two threads,
#                  each with all of its connections up; the last step, at -c,
#                  is measured twice (the default --ramp-tries 2)
#   status         503s from 8 connections fail the step even with p99 low
#   silent         connections the server never answers fail the step, though
#                  the ones it does answer keep p99 far under the threshold
#   sockets        connections that can't get a socket (ulimit -n) fail the
#                  step at once, without a second window
#   no step        a threshold the first step can't meet: text output says
#                  so, and the exit code is 1
#   ctrl-c         before the first step is measured: nothing to report, 130;
#                  after one passed: its results, stopped "interrupted"
#   steps          +n steps against a server that answers them all: every step
#                  up to -c passes, and stderr marks each window's edges
#                  ("gcannon: step N window open, n connections" / "... closed")
#   holds          a server that holds at most 5 connections: the step that
#                  goes past it fails on its connections, and max is the last
#                  step it held
#   paced          --rate with the step ramp: every connection keeps one request
#                  a second (-c 64, --rate 64), so each step's rate is its
#                  connection count
#   paced knee     --rate against the 2 ms server (~460 req/s), 10 req/s per
#                  connection: 8, 16 and 32 connections pass, 64 offers 640
#                  req/s, falls behind and fails on p99, and max is 32; the
#                  results' rate is the 32-connection step's share, 320 req/s
#   tries 3        --ramp-tries 3 on the knee: 8 fails three times before the
#                  ramp stops, and the results are still the 4-connection step's
#   best of 3      --ramp-tries 3 at the ceiling: -c is measured three times and
#                  the results are its window with the lowest p99, which
#                  ramp.best names
#   tries 1        --ramp-tries 1: a failing step is not measured again
#   arg errors     --ramp needs --ramp-p99 or --ramp-up, --ramp-step and
#                  --ramp-tries need --ramp-p99, which needs a unit, stays under
#                  5s, and refuses --tui; --ramp sits between -t and -c;
#                  --ramp-step takes x<factor> or +<n>; --ramp-tries 1 to 10
#   no ramp        without --ramp-p99 the output carries no ramp lines
#
# Run: make test-integration (or run this script directly)

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$HERE")"
GCANNON="${GCANNON:-$ROOT/gcannon}"

if [[ ! -x "$GCANNON" ]]; then
    echo "error: $GCANNON not built — run 'make' first" >&2
    exit 2
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "error: python3 is required" >&2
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
pass() { printf '    ok    %-19s %s\n' "$1" "$2"; }
fail() { printf '    FAIL  %-19s %s\n' "$1" "$2"; failures=$((failures + 1)); }

# Starts ramp_server.py; sets $PORT.
start_server() {
    local tag="$1"; shift
    python3 "$HERE/ramp_server.py" "$@" >"$TMP/$tag.out" 2>"$TMP/$tag.err" &
    echo $! >>"$PIDFILE"
    local _
    for _ in $(seq 1 100); do
        grep -q '^PORT ' "$TMP/$tag.out" 2>/dev/null && break
        sleep 0.05
    done
    PORT="$(awk '/^PORT /{print $2; exit}' "$TMP/$tag.out")"
    [[ -n "$PORT" ]]
}

# Runs gcannon with --json and prints, tab-separated: its exit code, the
# reported connections, ramp.max_connections, ramp.stopped, then one field per
# step joined by commas - each step's connections, retry, pass, p99, set_up
# and active - so a check can compare whole sequences.
run_ramp() {
    HOME="$TMP" "$GCANNON" "$@" --json 2>/dev/null >"$TMP/run.json"
    local rc=$?
    python3 -c '
import json, sys
try:
    d = json.load(open(sys.argv[1]))
    r = d["ramp"]
except (ValueError, KeyError):
    print("\t".join([sys.argv[2]] + ["-"] * 9)); sys.exit()
steps = r["steps"]
col = lambda f: ",".join(str(f(s)).lower() for s in steps)
print("\t".join([sys.argv[2], str(d["connections"]), str(r["max_connections"]), r["stopped"],
                 col(lambda s: s["connections"]), col(lambda s: s["retry"]),
                 col(lambda s: s["pass"]), col(lambda s: s["latency_us"]["p99"]),
                 col(lambda s: s["set_up"]), col(lambda s: s["active"])]))
' "$TMP/run.json" "$rc"
}

echo
echo "gcannon --ramp-p99"
echo

# ── knee: p99 ~ N * 2 ms against 12 ms ──
if start_server serial --service-ms 2; then
    IFS=$'\t' read -r rc conns max stopped steps retries passes p99s _ _ <<<"$(run_ramp \
        "http://127.0.0.1:$PORT/" -t 1 -c 32 -d 1s --ramp 1 --ramp-p99 12ms)"
    if [[ "$rc" == 0 && "$max" == 4 && "$conns" == 4 && "$stopped" == p99 &&
          "$steps" == "1,2,4,8,8" && "$retries" == "false,false,false,false,true" &&
          "$passes" == "true,true,true,false,false" ]]; then
        pass "knee" "steps=$steps p99=$p99s max=$max"
    else
        fail "knee" "rc=$rc conns=$conns max=$max stopped=$stopped steps=$steps retry=$retries pass=$passes p99=$p99s"
    fi
    SERIAL_PORT="$PORT"
else
    fail "knee" "ramp_server.py never started"
fi

if ! start_server fast; then
    fail "server" "ramp_server.py never started"
    exit 1
fi
FAST_PORT="$PORT"

# ── ceiling: +2 steps over two threads, one first connect in flight each ──
IFS=$'\t' read -r rc conns max stopped steps _ passes _ setup active <<<"$(run_ramp \
    "http://127.0.0.1:$FAST_PORT/" -t 2 -c 8 -d 1s --ramp 2 --ramp-step +2 --ramp-p99 1s \
    --connect-limit 1)"
if [[ "$rc" == 0 && "$max" == 8 && "$conns" == 8 && "$stopped" == ceiling &&
      "$steps" == "2,4,6,8,8" && "$passes" == "true,true,true,true,true" &&
      "$setup" == "$steps" && "$active" == "$steps" ]]; then
    pass "ceiling" "steps=$steps active=$active"
else
    fail "ceiling" "rc=$rc conns=$conns max=$max stopped=$stopped steps=$steps pass=$passes set_up=$setup active=$active"
fi

# ── status: 503 while more than 4 connections are open ──
if start_server busy --fail-over 4; then
    IFS=$'\t' read -r rc _ max stopped steps _ _ _ _ _ <<<"$(run_ramp \
        "http://127.0.0.1:$PORT/" -t 1 -c 16 -d 1s --ramp 2 --ramp-p99 1s)"
    if [[ "$rc" == 0 && "$max" == 4 && "$stopped" == status && "$steps" == "2,4,8,8" ]]; then
        pass "status" "steps=$steps max=$max"
    else
        fail "status" "rc=$rc max=$max stopped=$stopped steps=$steps"
    fi
else
    fail "status" "server never started"
fi

# ── silent: connections past the 4th are never answered ──
if start_server hold --hold-over 4; then
    IFS=$'\t' read -r rc _ max stopped steps _ _ p99s _ _ <<<"$(run_ramp \
        "http://127.0.0.1:$PORT/" -t 1 -c 16 -d 1s --ramp 2 --ramp-p99 500ms)"
    p99_at_8="${p99s##*,}"
    if [[ "$rc" == 0 && "$max" == 4 && "$stopped" == silent && "$steps" == "2,4,8,8" &&
          "$p99_at_8" =~ ^[0-9]+$ && "$p99_at_8" -lt 500000 ]]; then
        pass "silent" "steps=$steps max=$max (p99 at 8: ${p99_at_8}us)"
    else
        fail "silent" "rc=$rc max=$max stopped=$stopped steps=$steps p99=$p99s"
    fi
else
    fail "silent" "server never started"
fi

# ── sockets: 24 file descriptors run out before 32 connections ──
IFS=$'\t' read -r rc _ max stopped steps retries _ _ _ _ <<<"$(ulimit -n 24; run_ramp \
    "http://127.0.0.1:$FAST_PORT/" -t 1 -c 64 -d 1s --ramp 4 --ramp-p99 1s)"
if [[ "$rc" == 0 && "$stopped" == sockets && "$max" =~ ^[0-9]+$ && "$max" -ge 4 &&
      "${retries##*,}" == false ]]; then
    pass "sockets" "steps=$steps max=$max, no second window"
else
    fail "sockets" "rc=$rc max=$max stopped=$stopped steps=$steps retry=$retries"
fi

# ── no step: 1 ms is out of reach of a 2 ms-per-request server ──
if [[ -n "${SERIAL_PORT:-}" ]]; then
    out="$(HOME="$TMP" "$GCANNON" "http://127.0.0.1:$SERIAL_PORT/" -t 1 -c 8 -d 1s \
           --ramp 1 --ramp-p99 1ms 2>&1)"; rc=$?
    lines="$(grep -cE '^ +1 .*p99 over 1\.00ms' <<<"$out")"
    if (( rc == 1 )) && [[ "$lines" == 2 ]] &&
       grep -q 'measuring again' <<<"$out" &&
       grep -q 'Ramp:       held p99 within 1.00ms at no step; at 1, p99 over 1.00ms' <<<"$out"; then
        pass "no step" "exit 1, both windows over"
    else
        fail "no step" "rc=$rc step lines=$lines: $(grep 'Ramp:' <<<"$out" | tail -1)"
    fi
fi

# ── steps: +n steps, each window's edges marked on stderr ──
IFS=$'\t' read -r rc conns max stopped steps _ passes _ setup _ <<<"$(run_ramp \
    "http://127.0.0.1:$FAST_PORT/" -t 2 -c 8 -d 1s --ramp 2 --ramp-step +2 --ramp-p99 1s)"
edges="$(HOME="$TMP" "$GCANNON" "http://127.0.0.1:$FAST_PORT/" -t 2 -c 8 -d 1s --ramp 2 --ramp-step +2 \
    --ramp-p99 1s --json 2>&1 >/dev/null | grep -cE '^gcannon: step [0-9]+ window (open, [0-9]+ connections|closed)$')"
if [[ "$rc" == 0 && "$max" == 8 && "$conns" == 8 && "$stopped" == ceiling && "$edges" == 10 &&
      "$steps" == "2,4,6,8,8" && "$passes" == "true,true,true,true,true" && "$setup" == "$steps" ]]; then
    pass "steps" "steps=$steps"
else
    fail "steps" "rc=$rc conns=$conns max=$max stopped=$stopped steps=$steps pass=$passes set_up=$setup edges=$edges"
fi

# ── holds: a server that keeps at most 5 connections ──
if start_server full --close-over 5; then
    IFS=$'\t' read -r rc _ max stopped steps _ passes _ _ _ <<<"$(run_ramp \
        "http://127.0.0.1:$PORT/" -t 1 -c 16 -d 1s --ramp 2 --ramp-step +2 --ramp-p99 1s --warmup-max 2s)"
    if [[ "$rc" == 0 && "$max" == 4 && "$stopped" != ceiling && "$stopped" != "-" &&
          "$steps" == "2,4,6"* && "$passes" == "true,true,false"* ]]; then
        pass "holds" "steps=$steps max=$max stopped=$stopped"
    else
        fail "holds" "rc=$rc max=$max stopped=$stopped steps=$steps pass=$passes"
    fi
else
    fail "holds" "ramp_server.py never started"
fi

# ── paced: --rate with the step ramp, one request a second per connection ──
HOME="$TMP" "$GCANNON" "http://127.0.0.1:$FAST_PORT/" -t 2 -c 64 -d 2s --ramp 16 --ramp-step +16 \
    --ramp-p99 1s --rate 64 --json 2>/dev/null >"$TMP/paced.json"
rc=$?
got="$(python3 -c '
import json, sys
try:
    r = json.load(open(sys.argv[1]))["ramp"]
except (ValueError, KeyError):
    print("-"); sys.exit()
ratio = [s["rps"] / s["connections"] for s in r["steps"]]
ok = all(0.75 < x < 1.25 for x in ratio) and [s["connections"] for s in r["steps"]] == [16, 32, 48, 64, 64]
print("%s %s %s %s" % ("ok" if ok else "off", r["stopped"], r["max_connections"],
                       ",".join("%.2f" % x for x in ratio)))' "$TMP/paced.json")"
if (( rc == 0 )) && [[ "$got" == "ok ceiling 64 "* ]]; then
    pass "paced" "req/s per connection by step: ${got##* }"
else
    fail "paced" "rc=$rc got=$got"
fi

# ── paced knee: the threshold with --rate ──
if [[ -n "${SERIAL_PORT:-}" ]]; then
    IFS=$'\t' read -r rc conns max stopped steps _ passes p99s _ _ <<<"$(run_ramp \
        "http://127.0.0.1:$SERIAL_PORT/" -t 1 -c 64 -d 1s --ramp 8 --ramp-p99 50ms --rate 640)"
    # the results are the 32-connection step's, so its rate is that step's share: 320
    rate="$(python3 -c '
import json, sys
try:
    r = json.load(open(sys.argv[1]))["rate"]
except (ValueError, KeyError):
    print("-"); sys.exit()
print("%s %.2f" % (r["target"], r["ratio"]))' "$TMP/run.json")"
    if [[ "$rc" == 0 && "$max" == 32 && "$conns" == 32 && "$stopped" == p99 &&
          "$steps" == "8,16,32,64,64" && "$passes" == "true,true,true,false,false" &&
          "${rate% *}" == 320 ]] && awk -v r="${rate#* }" 'BEGIN { exit !(r > 0.9 && r < 1.1) }'; then
        pass "paced knee" "steps=$steps p99=$p99s max=$max rate=$rate"
    else
        fail "paced knee" "rc=$rc conns=$conns max=$max stopped=$stopped steps=$steps pass=$passes p99=$p99s rate=$rate"
    fi
else
    fail "paced knee" "the 2 ms server never started"
fi

# ── tries 3: the knee gets three windows at 8 before the ramp stops ──
if [[ -n "${SERIAL_PORT:-}" ]]; then
    IFS=$'\t' read -r rc conns max stopped steps retries passes _ _ _ <<<"$(run_ramp \
        "http://127.0.0.1:$SERIAL_PORT/" -t 1 -c 32 -d 1s --ramp 1 --ramp-p99 12ms --ramp-tries 3)"
    if [[ "$rc" == 0 && "$max" == 4 && "$conns" == 4 && "$stopped" == p99 &&
          "$steps" == "1,2,4,8,8,8" && "$retries" == "false,false,false,false,true,true" &&
          "$passes" == "true,true,true,false,false,false" ]]; then
        pass "tries 3" "steps=$steps"
    else
        fail "tries 3" "rc=$rc conns=$conns max=$max stopped=$stopped steps=$steps retry=$retries pass=$passes"
    fi
fi

# ── best of 3: -c takes all three windows, and the results are its lowest p99 ──
IFS=$'\t' read -r rc conns max stopped steps _ passes _ _ _ <<<"$(run_ramp \
    "http://127.0.0.1:$FAST_PORT/" -t 2 -c 8 -d 1s --ramp 2 --ramp-step +2 --ramp-p99 1s --ramp-tries 3)"
best="$(python3 -c '
import json, sys
try:
    d = json.load(open(sys.argv[1])); r = d["ramp"]
except (ValueError, KeyError):
    print("-"); sys.exit()
last = [i for i, s in enumerate(r["steps"]) if s["connections"] == 8]
low = min(last, key=lambda i: r["steps"][i]["latency_us"]["p99"])
p99 = r["steps"][r["best"]]["latency_us"]["p99"]
ok = r["best"] in last and p99 == r["steps"][low]["latency_us"]["p99"] and d["latency_us"]["p99"] == p99
print("%s %d" % ("ok" if ok else "off", r["best"]))' "$TMP/run.json")"
if [[ "$rc" == 0 && "$max" == 8 && "$stopped" == ceiling && "$steps" == "2,4,6,8,8,8" &&
      "$passes" == "true,true,true,true,true,true" && "$best" == "ok "* ]]; then
    pass "best of 3" "steps=$steps best=${best#ok }"
else
    fail "best of 3" "rc=$rc max=$max stopped=$stopped steps=$steps pass=$passes best=$best"
fi

# ── tries 1: a failing step is not measured again ──
if [[ -n "${SERIAL_PORT:-}" ]]; then
    IFS=$'\t' read -r rc _ max stopped steps _ _ _ _ _ <<<"$(run_ramp \
        "http://127.0.0.1:$SERIAL_PORT/" -t 1 -c 32 -d 1s --ramp 1 --ramp-p99 12ms --ramp-tries 1)"
    if [[ "$rc" == 0 && "$max" == 4 && "$stopped" == p99 && "$steps" == "1,2,4,8" ]]; then
        pass "tries 1" "steps=$steps"
    else
        fail "tries 1" "rc=$rc max=$max stopped=$stopped steps=$steps"
    fi
fi

# ── ctrl-c ──
interrupt() {   # $1: seconds before SIGINT; then gcannon's arguments
    local after="$1"; shift
    HOME="$TMP" "$GCANNON" "$@" >"$TMP/intr.out" 2>"$TMP/intr.err" &
    local pid=$!
    sleep "$after"
    kill -INT "$pid"
    wait "$pid"
}
interrupt 0.6 "http://127.0.0.1:$FAST_PORT/" -t 1 -c 8 -d 1s --ramp 2 --ramp-p99 1s
rc=$?
if (( rc == 130 )) && grep -q 'nothing to report' "$TMP/intr.err"; then
    pass "ctrl-c first step" "exit 130"
else
    fail "ctrl-c first step" "rc=$rc $(tail -1 "$TMP/intr.err")"
fi
interrupt 1.6 "http://127.0.0.1:$FAST_PORT/" -t 1 -c 8 -d 1s --ramp 2 --ramp-p99 1s --json
rc=$?
got="$(python3 -c '
import json, sys
try:
    d = json.load(open(sys.argv[1]))
    print(d["ramp"]["stopped"], d["ramp"]["max_connections"], d["connections"])
except (ValueError, KeyError):
    print("-")' "$TMP/intr.out")"
if (( rc == 0 )) && [[ "$got" == "interrupted 2 2" ]]; then
    pass "ctrl-c later" "stopped, max, connections = $got"
else
    fail "ctrl-c later" "rc=$rc got=$got"
fi

# ── arg errors ──
check_err() {
    local name="$1" want="$2"; shift 2
    local out rc
    out="$(HOME="$TMP" "$GCANNON" "$@" 2>&1)"; rc=$?
    if (( rc != 0 )) && grep -q -- "$want" <<<"$out"; then
        pass "$name" "$(head -1 <<<"$out")"
    else
        fail "$name" "rc=$rc out=$(head -1 <<<"$out")"
    fi
}
U="http://127.0.0.1:1/"
check_err "ramp alone"          "needs --ramp-p99 or --ramp-up"   "$U" -c 8 -t 1 -d 1s --ramp 2
check_err "ramp-step alone"     "needs --ramp-p99"   "$U" -c 8 -t 1 -d 1s --ramp-step x2
check_err "ramp-tries alone"    "ramp-tries needs --ramp-p99"   "$U" -c 8 -t 1 -d 1s --ramp-tries 3
check_err "ramp-tries 0"        "from 1 to 10 (got '0')"        "$U" -c 8 -t 1 -d 1s --ramp-p99 5ms --ramp-tries 0
check_err "ramp-tries 11"       "from 1 to 10 (got '11')"       "$U" -c 8 -t 1 -d 1s --ramp-p99 5ms --ramp-tries 11
check_err "ramp-tries x"        "from 1 to 10 (got 'x')"        "$U" -c 8 -t 1 -d 1s --ramp-p99 5ms --ramp-tries x
check_err "p99 with no unit"    "with its unit"     "$U" -c 8 -t 1 -d 1s --ramp-p99 5
check_err "p99 of 0"            "with its unit"     "$U" -c 8 -t 1 -d 1s --ramp-p99 0ms
check_err "p99 of 5s"           "under 5s"          "$U" -c 8 -t 1 -d 1s --ramp-p99 5s
check_err "p99 with --tui"      "with --tui"        "$U" -c 8 -t 1 -d 1s --ramp-p99 5ms --tui
check_err "ramp below -t"       "at least -t"       "$U" -c 8 -t 2 -d 1s --ramp-p99 5ms --ramp 1
check_err "ramp above -c"       "above -c"          "$U" -c 8 -t 1 -d 1s --ramp-p99 5ms --ramp 9
check_err "ramp-step x1"        "ramp-step takes"   "$U" -c 8 -t 1 -d 1s --ramp-p99 5ms --ramp-step x1
check_err "ramp-step +0"        "ramp-step takes"   "$U" -c 8 -t 1 -d 1s --ramp-p99 5ms --ramp-step +0
check_err "ramp-step 2"         "ramp-step takes"   "$U" -c 8 -t 1 -d 1s --ramp-p99 5ms --ramp-step 2

# ── no ramp: nothing changes without --ramp-p99 ──
out="$(HOME="$TMP" "$GCANNON" "http://127.0.0.1:$FAST_PORT/" -c 8 -t 1 -d 1s 2>&1)"
json="$(HOME="$TMP" "$GCANNON" "http://127.0.0.1:$FAST_PORT/" -c 8 -t 1 -d 1s --json 2>/dev/null)"
if grep -qE '^  Ramp:|per step' <<<"$out"; then
    fail "no ramp" "ramp lines printed without --ramp-p99"
elif grep -q '"ramp"' <<<"$json"; then
    fail "no ramp" "a ramp block in the JSON without --ramp-p99"
elif ! grep -q 'Status codes: 2xx=' <<<"$out"; then
    fail "no ramp" "the usual results are missing"
else
    pass "no ramp" "output unchanged"
fi

echo
if (( failures )); then
    echo "$failures check(s) failed"
    exit 1
fi
echo "all checks passed"
