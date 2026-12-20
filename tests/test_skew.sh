#!/usr/bin/env bash
#
# --skew: a window with every connection busy, then the connections of a share
# of the server's CPUs go quiet, and the window again.
#
#   groups         a server with one pinned process per CPU: each of its CPUs is
#                  found, a connection's readings all name the same one, half of
#                  them go quiet with every connection they serve, and the rest
#                  carry the second window
#   report         the plan in the banner, the Skew lines after the results, and
#                  the marks on stderr at the edges of both windows
#   kept closed    quiet connections the server closes are counted, and never
#                  reopened; the busy ones keep going
#   busy closed    after the skew no connection is opened: busy ones the
#                  server closes inside the skewed window are counted once
#                  each and gone, none reopened
#   keep           --skew-keep 2: two of the server's four CPUs keep their load
#   active         --skew-active 20: exactly 20 connections stay busy, all on
#                  the CPUs kept; more than those CPUs hold fails the run
#   keep busiest   the CPU kept is the one holding the most connections, not
#                  the lowest-numbered: one process with twice the listeners
#                  of the other holds the 70 that stay busy
#   one loop       a server on one CPU has nothing to skew: none goes quiet
#   server CPUs    --skew-cpus names the server's CPUs: readings that name
#                  others are left out, so naming the wrong ones places nothing
#   unplaced quiet with one of the server's two CPUs named, the connections on
#                  the other can't be placed: they go quiet, and only those
#                  placed on a CPU that keeps its load stay busy
#   cost           --skew-cost: at a --rate, 16 connections spread over the
#                  CPUs send the second request; after the skew, 16 on the two
#                  CPUs kept do. Nothing goes quiet, each request keeps its
#                  rate in both windows, and the pace is back after the
#                  readings' closed loop
#   cost report    its plan, Skew lines and stderr marks
#   cost readings  the readings' closed loop sends the first request only: the
#                  server gets no more of the second than were on their way
#   arg errors     a bad --skew or --skew-settle, and the options --skew refuses
#   no flags       without it, no skew lines or keys appear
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
pass() { printf '    ok    %-17s %s\n' "$1" "$2"; }
fail() { printf '    FAIL  %-17s %s\n' "$1" "$2"; failures=$((failures + 1)); }

# Starts skew_server.py with the given options; sets $PORT, $NPROC and $SERVER.
start_server() {
    local tag="$1"; shift
    python3 "$HERE/skew_server.py" "$@" >"$TMP/$tag.out" 2>"$TMP/$tag.err" &
    SERVER=$!
    echo "$SERVER" >>"$PIDFILE"
    local _
    for _ in $(seq 1 100); do
        grep -q '^PORT ' "$TMP/$tag.out" 2>/dev/null && break
        sleep 0.05
    done
    PORT="$(awk '/^PORT /{print $2; exit}' "$TMP/$tag.out")"
    NPROC="$(awk '/^PORT /{print split($4, a, ","); exit}' "$TMP/$tag.out")"
    [[ -n "$PORT" ]]
}

stop_server() {
    kill "$SERVER" 2>/dev/null
    wait "$SERVER" 2>/dev/null
}

# Runs gcannon with --json; its exit code is $rc, the JSON in $TMP/run.json.
run_json() {
    "$GCANNON" "$@" --json >"$TMP/run.json" 2>"$TMP/run.err"
    rc=$?
}

# check <name> <expression> [arg]: d is the whole object, s its skew block, n the
# server's processes, sys.argv[4] the optional argument
check() {
    local shown
    if (( rc == 0 )) && shown="$(python3 -I -c '
import json, sys
d = json.load(open(sys.argv[1])); s = d.get("skew", {}); n = int(sys.argv[3])
if not eval(sys.argv[2]): sys.exit(1)
print("cpus=%s quiet=%s conns=%s/%s agree=%.2f even=%.0f ratio=%.2f closed=%s" % (
    s["cpus"], s["cpus_quiet"], s["connections_quiet"], s["connections"], s["agreement"],
    s["even"]["rps"], s["ratio"], s["quiet_closed_by_server"]))' "$TMP/run.json" "$2" "$NPROC" "${3:-}")"; then
        pass "$1" "$shown"
    else
        fail "$1" "rc=$rc $(head -c 400 "$TMP/run.json" | tr '\n' ' ') $(tail -1 "$TMP/run.err")"
    fi
}

echo
echo "gcannon --skew"
echo

NCPU="$(python3 -c 'import os; print(len(os.sched_getaffinity(0)))')"
if (( NCPU < 2 )); then
    echo "    skip  groups, report, kept closed: they need 2 CPUs, this has $NCPU"
else
    # ── groups: every CPU found, half of them quiet ──
    start_server groups --procs 4
    run_json "http://127.0.0.1:$PORT/" -c 64 -t 2 -d 1s --skew-keep 2 --skew-settle 0
    check "keep" 's["keep"]==2 and s["cpus"]==n and s["cpus_quiet"]==n-2 and "share_pct" not in s'
    run_json "http://127.0.0.1:$PORT/" -c 64 -t 2 -d 1s --skew-keep 2 --skew-active 20 --skew-settle 0
    check "active" 's["active"]==20 and s["connections"]-s["connections_quiet"]==20 and s["cpus_quiet"]==n-2'
    out="$("$GCANNON" "http://127.0.0.1:$PORT/" -c 64 -t 2 -d 1s --skew-keep 1 \
           --skew-active 60 --skew-settle 0 2>&1)"; rcx=$?
    if (( rcx != 0 )) && grep -qF "the CPU that keeps its load holds" <<<"$out"; then
        pass "active too many" "$(grep -F Error <<<"$out")"
    else
        fail "active too many" "rc=$rcx $(grep -E 'Error|Skew: +[0-9]' <<<"$out" | tr '\n' ' ')"
    fi
    run_json "http://127.0.0.1:$PORT/" -c 64 -t 2 -d 2s --skew 50% --skew-settle 1s
    check "groups" 's["cpus"]==n and s["cpus_quiet"]==n//2 and s["agreement"]>=0.9 and s["looks"]==16 and s["connections"]==64 and 0<s["connections_quiet"]<64 and s["connections_unplaced"]<=2 and s["quiet_closed_by_server"]==0 and s["even"]["rps"]>0 and s["ratio"]>0 and d["rps"]>0 and d["reconnects"]==0'

    # ── report ──
    out="$("$GCANNON" "http://127.0.0.1:$PORT/" -c 64 -t 2 -d 1s --skew 50% \
           --skew-settle 0 2>&1)"
    if grep -qF "Skew:      a window with every connection busy" <<<"$out" &&
       grep -qE "Skew:       $((NPROC / 2)) of $NPROC server CPUs quiet: [0-9]+ of 64 connections" <<<"$out" &&
       grep -qE "even .* req/s \(p99 .*\), skewed [0-9.]+ of it" <<<"$out" &&
       [[ "$(grep -E '^gcannon: (even|skewed) window (open|closed)$' <<<"$out" | tr '\n' ' ')" == \
          "gcannon: even window open gcannon: even window closed gcannon: skewed window open gcannon: skewed window closed " ]]; then
        pass "report" "$(grep -E 'Skew: +[0-9]' <<<"$out" | sed 's/^ *//')"
    else
        fail "report" "$(grep -E 'Skew|even' <<<"$out" | tr '\n' ' ')"
    fi
    stop_server

    # ── keep busiest: the CPU kept holds the most connections ──
    # The second CPU's process has two listeners to the first's one, so it
    # takes about 93 of the 140 connections and the first about 47: only it
    # holds the 70 that stay busy.
    start_server busiest --procs 2 --weights 1,2
    run_json "http://127.0.0.1:$PORT/" -c 140 -t 2 -d 1s --skew-keep 1 --skew-active 70 --skew-settle 0
    check "keep busiest" 's["cpus"]==2 and s["cpus_quiet"]==1 and s["connections"]-s["connections_quiet"]==70'
    stop_server

    # ── kept closed: the server closes the quiet ones, and they stay closed ──
    start_server closer --procs 4 --idle-timeout 1
    run_json "http://127.0.0.1:$PORT/" -c 64 -t 2 -d 2s --skew 50% --skew-settle 2s
    check "kept closed" 's["connections_quiet"]>0 and s["quiet_closed_by_server"]==s["connections_quiet"] and s["busy_closed_by_server"]==0 and d["reconnects"]==0 and d["errors"]["read"]==0 and d["rps"]>0'
    stop_server

    # ── busy closed: half a second into the skewed window the server closes
    #    every connection still sending. Each counts once, as busy, none is
    #    reopened, and the window measured the traffic before the closes ──
    start_server capped --procs 4 --close-on-signal 0.5
    "$GCANNON" "http://127.0.0.1:$PORT/" -c 64 -t 2 -d 2s --skew-keep 2 --skew-settle 1s \
        --json >"$TMP/run.json" 2>"$TMP/run.err" &
    gpid=$!
    for _ in $(seq 1 400); do
        grep -q '^gcannon: skewed window open' "$TMP/run.err" 2>/dev/null && break
        sleep 0.05
    done
    kill -USR1 "$SERVER" 2>/dev/null
    wait "$gpid"; rc=$?
    check "busy closed" 's["busy_closed_by_server"]>0 and s["busy_closed_by_server"]==s["connections"]-s["connections_quiet"] and s["quiet_closed_by_server"]==0 and d["reconnects"]==0 and d["rps"]>0'
    stop_server

    # ── cost: the second request moves onto the CPUs kept; nothing goes quiet ──
    printf 'GET / HTTP/1.1\r\nHost: x\r\n\r\n' >"$TMP/first.raw"
    printf 'GET /spin?us=200 HTTP/1.1\r\nHost: x\r\n\r\n' >"$TMP/second.raw"
    COST=(--raw "$TMP/first.raw,$TMP/second.raw" -c 64 -t 2 -d 1s --rate 640
          --skew-keep 2 --skew-active 16 --skew-cost --skew-settle 1s)
    start_server cost --procs 4
    run_json "http://127.0.0.1:$PORT/" "${COST[@]}"
    check "cost" 's["cost"]["cpus_switched"]==2 and s["cost"]["connections_switched"]==16 and s["cpus_quiet"]==0 and s["connections_quiet"]==0 and s["agreement"]>=0.9 and all(0.9<=r["ratio"]<=1.1 for w in ("even", "skewed") for r in s["cost"][w]) and s["cost"]["even"][1]["p50_us"]>=200 and s["cost"]["skewed"][1]["p50_us"]>=200 and 0.9<=d["rate"]["ratio"]<=1.1 and len(d["per_template"])==2'
    out="$("$GCANNON" "http://127.0.0.1:$PORT/" "${COST[@]}" 2>&1)"
    if grep -qF "Skew:      a window with 16 connections on the second request, spread over the server's CPUs; then 16 connections on 2 of its CPUs take it" <<<"$out" &&
       grep -qE "Skew: +16 of 64 connections, on 2 of $NPROC server CPUs, took the second request" <<<"$out" &&
       grep -qE "second request: even [0-9.]+ of its rate \(p99 [^)]+\), skewed [0-9.]+ \(p99 [^)]+\)" <<<"$out" &&
       grep -qx "gcannon: closed loop for the readings" <<<"$out" &&
       grep -qE "^gcannon: skew: 16 connections on 2 of $NPROC server CPUs took the second request" <<<"$out"; then
        pass "cost report" "$(grep -E 'second request:' <<<"$out" | sed 's/^ *//')"
    else
        fail "cost report" "$(grep -E 'Skew|request|closed loop' <<<"$out" | tr '\n' ' ')"
    fi
    stop_server

    # ── cost readings: every connection sends the first request meanwhile ──
    # The second in a closed loop takes a CPU for each connection that sends
    # it, and a runtime that then answers the rest too seldom leaves them
    # unplaced. Between gcannon's mark for the readings and its skew line the
    # server should get no more /spin than the 16 that may be on their way
    # (a few more on a slow box, from just after the switch); before 0.16.1
    # the 16 sent them back to back, thousands of them.
    start_server costlog --procs 4 --log "$TMP/requests.log"
    { "$GCANNON" "http://127.0.0.1:$PORT/" "${COST[@]}" 2>&1 >/dev/null; } |
        while IFS= read -r line; do printf '%s %s\n' "$(date +%s%N)" "$line"; done >"$TMP/costlog.err"
    stop_server
    if shown="$(python3 -I -c '
import sys
marks = {}
for line in open(sys.argv[1]):
    ts, _, text = line.rstrip("\n").partition(" ")
    if text == "gcannon: closed loop for the readings":
        marks["from"] = int(ts)
    elif text.startswith("gcannon: skew: "):
        marks["to"] = int(ts)
if len(marks) < 2:
    sys.exit("no marks")
spin = total = 0
for line in open(sys.argv[2]):
    ts, path = line.split()
    if marks["from"] <= int(ts) < marks["to"]:
        total += 1
        spin += path.startswith("/spin")
print("%d of %d requests in the readings were /spin" % (spin, total))
sys.exit(0 if total > 1000 and spin <= 32 else 1)' "$TMP/costlog.err" "$TMP/requests.log")"; then
        pass "cost readings" "$shown"
    else
        fail "cost readings" "$shown"
    fi
fi

# ── server CPUs: with --skew-cpus, readings that name other CPUs are left out ──
if (( NCPU < 2 )); then
    echo "    skip  server CPUs: needs 2 CPUs"
else
    start_server srvcpus --procs 2
    cpus="$(awk '/^PORT /{print $4; exit}' "$TMP/srvcpus.out")"
    run_json "http://127.0.0.1:$PORT/" -c 16 -t 2 -d 1s --skew 50% --skew-settle 0 --skew-cpus "$cpus"
    check "server CPUs" 's["server_cpus"]==sys.argv[4] and s["cpus"]==n and s["cpus_quiet"]==n//2 and s["connections_quiet"]>0' "$cpus"
    other="$(python3 -c 'import os,sys; c=set(map(int,sys.argv[1].split(","))); print(next(x for x in range(4096) if x not in c))' "$cpus")"
    out="$("$GCANNON" "http://127.0.0.1:$PORT/" -c 16 -t 2 -d 1s --skew 50% --skew-settle 0 \
           --skew-cpus "$other" 2>&1)"; rcx=$?
    if (( rcx != 0 )) && grep -qF "no reading placed a connection on a CPU" <<<"$out"; then
        pass "other CPUs" "--skew-cpus $other: $(grep -F Error <<<"$out")"
    else
        fail "other CPUs" "rc=$rcx $(grep -E 'Error|Skew: +[0-9]' <<<"$out" | tr '\n' ' ')"
    fi
    run_json "http://127.0.0.1:$PORT/" -c 16 -t 2 -d 1s --skew 50% --skew-settle 0 --skew-cpus "${cpus%%,*}"
    check "unplaced quiet" 's["cpus"]==1 and s["cpus_quiet"]==0 and s["connections_unplaced"]>0 and s["connections_quiet"]==s["connections_unplaced"] and d["rps"]>0'
    stop_server
fi

# ── one loop: nothing to skew ──
start_server one --procs 1
run_json "http://127.0.0.1:$PORT/" -c 16 -t 2 -d 1s --skew 50% --skew-settle 0
check "one loop" 's["cpus"]==1 and s["cpus_quiet"]==0 and s["connections_quiet"]==0 and s["ratio"]>0'
stop_server

# ── arg errors ──
check_err() {
    local name="$1" want="$2"; shift 2
    local out rcx
    out="$("$GCANNON" "$@" 2>&1)"; rcx=$?
    if (( rcx != 0 )) && grep -qF -- "$want" <<<"$out"; then
        pass "$name" "$(head -1 <<<"$out")"
    else
        fail "$name" "rc=$rcx out=$(head -1 <<<"$out")"
    fi
}
U="http://127.0.0.1:1/"
check_err "skew of nothing"   "takes a share of the server's CPUs"        "$U" -c 8 -t 2 -d 1s --skew 0
check_err "skew of all"       "takes a share of the server's CPUs"        "$U" -c 8 -t 2 -d 1s --skew 100%
check_err "skew not a number" "takes a share of the server's CPUs"        "$U" -c 8 -t 2 -d 1s --skew abc
check_err "settle alone"      "--skew-settle needs --skew"                "$U" -c 8 -t 2 -d 1s --skew-settle 5s
check_err "settle negative"   "--skew-settle must not be negative"        "$U" -c 8 -t 2 -d 1s --skew 50% --skew-settle -1s
check_err "skew with --rate"  "--skew cannot be combined with --rate"     "$U" -c 8 -t 2 -d 1s --skew 50% --rate 100
check_err "skew with -r"      "--skew cannot be combined with -r"         "$U" -c 8 -t 2 -d 1s --skew 50% -r 10
check_err "skew with --ws"    "--skew cannot be combined with --ws"       "$U" -c 8 -t 2 -d 1s --skew 50% --ws
check_err "skew with p99"     "--skew cannot be combined with --ramp-p99" "$U" -c 8 -t 2 -d 1s --skew 50% --ramp-p99 5ms
check_err "skew over https"   "--skew takes http:// only"                 "https://127.0.0.1:1/" -c 8 -t 2 -d 1s --skew 50%
check_err "cpus alone"        "--skew-cpus needs --skew"                  "$U" -c 8 -t 2 -d 1s --skew-cpus 0-3
check_err "keep of none"      "--skew-keep takes a number of the server's CPUs" "$U" -c 8 -t 2 -d 1s --skew-keep 0
check_err "keep not a number" "--skew-keep takes a number of the server's CPUs" "$U" -c 8 -t 2 -d 1s --skew-keep 2x
check_err "keep and share"    "--skew and --skew-keep cannot be combined" "$U" -c 8 -t 2 -d 1s --skew 50% --skew-keep 2
check_err "keep with --rate"  "--skew-keep cannot be combined with --rate" "$U" -c 8 -t 2 -d 1s --skew-keep 2 --rate 100
check_err "active alone"      "--skew-active needs --skew or --skew-keep" "$U" -c 8 -t 2 -d 1s --skew-active 4
check_err "active of none"    "--skew-active takes a number of connections" "$U" -c 8 -t 2 -d 1s --skew-keep 2 --skew-active 0
check_err "active of all"     "--skew-active (8) must be below -c (8)"   "$U" -c 8 -t 2 -d 1s --skew-keep 2 --skew-active 8
check_err "cpus not a list"   "--skew-cpus takes the server's CPUs"       "$U" -c 8 -t 2 -d 1s --skew 50% --skew-cpus abc
check_err "cpus backwards"    "--skew-cpus takes the server's CPUs"       "$U" -c 8 -t 2 -d 1s --skew 50% --skew-cpus 3-1
check_err "cpus empty item"   "--skew-cpus takes the server's CPUs"       "$U" -c 8 -t 2 -d 1s --skew 50% --skew-cpus 0,,2
check_err "cpus negative"     "--skew-cpus takes the server's CPUs"       "$U" -c 8 -t 2 -d 1s --skew 50% --skew-cpus -1
check_err "cpus too high"     "--skew-cpus takes the server's CPUs"       "$U" -c 8 -t 2 -d 1s --skew 50% --skew-cpus 4096
check_err "skew off host"     "needs the server on this host"             "http://192.0.2.1:80/" -c 8 -t 2 -d 1s --skew 50%
check_err "cost alone"        "--skew-cost needs --skew-active"           "$U" -c 8 -t 2 -d 1s --skew-cost
check_err "cost all busy"     "--skew-cost needs --skew-active"           "$U" -c 8 -t 2 -d 1s --skew-keep 2 --skew-cost --rate 100
check_err "cost closed loop"  "--skew-cost needs --rate"                  "$U" -c 8 -t 2 -d 1s --skew-keep 2 --skew-active 4 --skew-cost
check_err "cost one request"  "--skew-cost takes two --raw templates"     "$U" -c 8 -t 2 -d 1s --skew-keep 2 --skew-active 4 --skew-cost --rate 100

# ── nothing changes without it ──
start_server plain --procs 1
out="$("$GCANNON" "http://127.0.0.1:$PORT/" -c 8 -t 1 -d 1s 2>&1)"
json="$("$GCANNON" "http://127.0.0.1:$PORT/" -c 8 -t 1 -d 1s --json 2>/dev/null)"
if grep -qE 'Skew|even window' <<<"$out"; then
    fail "no flags" "skew lines printed without --skew"
elif grep -qE '"skew"' <<<"$json"; then
    fail "no flags" "a skew key in the JSON without --skew"
else
    pass "no flags" "output unchanged"
fi
stop_server

echo
if (( failures )); then
    echo "$failures check(s) failed"
    exit 1
fi
echo "all checks passed"
