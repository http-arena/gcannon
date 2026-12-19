#!/usr/bin/env bash
#
# --session-rate: sessions arrive at a rising rate, each sends its own number
# of requests with think times between them, then closes its connection.
# session_server.py logs every connection as it ends: the requests it
# carried, their path (the template), how it ended and the gaps between a
# response and the next request.
#
#   arrivals       each window's arrivals are its rate times its length, within
#                  what a Poisson count varies by (4 sigma)
#   requests       the requests per connection, as the server counts them,
#                  follow --session-requests: a range and the spikes in it,
#                  each share within 4 sigma
#   mix            each connection sends one template, and the templates'
#                  shares of the connections follow --session-mix
#   think          the server's mean gap from a response to the next request
#                  is --think's mean, a mixture of two exponentials
#   addr-span      --addr-span spreads the connections over its addresses
#   fin            every connection a session ends closes with a FIN: the
#                  server reads an end of stream, never a reset, with nothing
#                  of a request left unanswered
#   marks          stderr marks each step's start and each window's edges
#   json           the sessions block and its steps and timeline carry what
#                  they should, and the top level is the best window's
#   close header   a server closing every 4th response with Connection: close:
#                  10-request sessions go on over three connections (4, 4, 2),
#                  2 reconnects a session, nothing retried, no errors
#   close silent   the same server closing without a word, between requests
#   close, no think   ...and with no think time, so each request after the
#                  close goes out on the closed connection: it is sent again
#                  once on a new one, and counted, still with no errors
#   dropped        -c 2 can't hold the sessions arriving: the window fails on
#                  them, twice (--ramp-tries 2), and the exit code is 1
#   same rate      a step at the rate of the one before opens its window as it
#                  begins, without --settle; one at a new rate still settles
#   p99            a server answering one request at a time, 2 ms each: the
#                  steps pass until the third, whose p99 goes over 100 ms
#   seed           --seed gives the same sessions on every run: the server sees
#                  the same request counts, connection after connection
#   ctrl-c         before the first window: nothing to report, 130; after one:
#                  its results, stopped "interrupted"
#   https          sessions over TLS (skipped without kernel TLS)
#   no sessions    without --session-rate the output carries no session lines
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

# Starts session_server.py, logging to $TMP/<tag>.log; sets $PORT and $SERVER.
start_server() {
    local tag="$1"; shift
    python3 "$HERE/session_server.py" --log "$TMP/$tag.log" "$@" >"$TMP/$tag.out" 2>"$TMP/$tag.err" &
    SERVER=$!
    echo "$SERVER" >>"$PIDFILE"
    local _
    for _ in $(seq 1 100); do
        grep -q '^PORT ' "$TMP/$tag.out" 2>/dev/null && break
        sleep 0.05
    done
    PORT="$(awk '/^PORT /{print $2; exit}' "$TMP/$tag.out")"
    [[ -n "$PORT" ]]
}

# Stops the server once the connections gcannon closed on its way out have
# been logged.
stop_server() {
    sleep 0.3
    kill "$SERVER" 2>/dev/null
    wait "$SERVER" 2>/dev/null
}

# Runs gcannon with --json: its exit code in $rc, the JSON in $TMP/run.json,
# stderr in $TMP/run.err.
run_json() {
    HOME="$TMP" "$GCANNON" "$@" --json >"$TMP/run.json" 2>"$TMP/run.err"
    rc=$?
}

# ev <log> <expression> [show]: true when the expression holds. rc is
# gcannon's exit code, d its JSON, s the sessions block, st its steps, w(f) a
# field over the steps, c the server's connections (one dict per line of the
# log), and n(x) how many of them x holds for. With show, prints that
# expression's value instead.
ev() {
    python3 -I -c '
import json, sys
try:
    d = json.load(open(sys.argv[1]))
except ValueError:
    d = {}
s = d.get("sessions", {}); st = s.get("steps", [])
w = lambda f: [x[f] for x in st]
c = [json.loads(l) for l in open(sys.argv[2])] if sys.argv[2] else []
n = lambda f: sum(1 for x in c if f(x))
rc = int(sys.argv[3])
v = eval(sys.argv[4])
if len(sys.argv) > 5:
    print(v)
else:
    sys.exit(0 if v else 1)' "$TMP/run.json" "$1" "${rc:-0}" "$2" ${3:+show}
}

# check <name> <log> <expression> <what to show>
check() {
    if ev "$2" "$3"; then
        pass "$1" "$(ev "$2" "$4" show)"
    else
        fail "$1" "rc=$rc $(ev "$2" "$4" show 2>&1 | head -c 400)"
    fi
}

echo
echo "gcannon --session-rate"
echo

for t in 0 1 2; do
    printf 'GET /t%d HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n' "$t" >"$TMP/t$t.raw"
done

# ── one run, many checks: two steps of 150 then 300 sessions a second ──
if start_server mix --host 0.0.0.0; then
    run_json "http://127.0.0.1:$PORT/" --raw "$TMP/t0.raw,$TMP/t1.raw,$TMP/t2.raw" \
        -c 1024 -t 2 -d 3s --settle 1s --session-rate 150,300 \
        --session-requests 1-4:40,10:30,20:20,7:10 --think 2ms:50,20ms:50 \
        --session-mix 60,30,10 --addr-span 4
    stop_server
    L="$TMP/mix.log"
    check "arrivals" "$L" \
        'rc == 0 and w("step") == [1, 2] and all(abs(x["arrivals"] - x["rate"] * x["elapsed_sec"]) < 4 * (x["rate"] * x["elapsed_sec"]) ** 0.5 for x in st)' \
        '"arrivals/s by window: " + ", ".join("%.0f of %d" % (x["arrivals"] / x["elapsed_sec"], x["rate"]) for x in st)'
    # every count from 1 to 4 a tenth, 7 a tenth, 10 three, 20 two; counts
    # else are sessions gcannon's exit cut short
    check "requests" "$L" \
        'all(abs(n(lambda x, k=k: x["n"] == k) / len(c) - p) < 4 * (p * (1 - p) / len(c)) ** 0.5 + 0.005 for k, p in [(1, .1), (2, .1), (3, .1), (4, .1), (7, .1), (10, .3), (20, .2)]) and n(lambda x: x["n"] not in (1, 2, 3, 4, 7, 10, 20)) <= max(5, len(c) // 50)' \
        '"%d connections: " % len(c) + ", ".join("%d %.3f" % (k, n(lambda x, k=k: x["n"] == k) / len(c)) for k in (1, 2, 3, 4, 7, 10, 20))'
    check "mix" "$L" \
        'all(len(x["paths"]) == 1 for x in c) and all(abs(n(lambda x, p=p: x["paths"] == [p]) / len(c) - q) < 0.05 for p, q in [("/t0", .6), ("/t1", .3), ("/t2", .1)])' \
        '", ".join("%s %.3f" % (p, n(lambda x, p=p: x["paths"] == [p]) / len(c)) for p in ("/t0", "/t1", "/t2"))'
    check "think" "$L" \
        'abs(sum(x["gap_sum"] for x in c) / sum(x["gaps"] for x in c) / 0.011 - 1) < 0.12' \
        '"mean gap %.2f ms over %d, want 11" % (1000 * sum(x["gap_sum"] for x in c) / sum(x["gaps"] for x in c), sum(x["gaps"] for x in c))'
    check "addr-span" "$L" \
        'all(abs(n(lambda x, a=a: x["addr"] == a) / len(c) - 0.25) < 0.05 for a in ("127.0.0.1", "127.0.0.2", "127.0.0.3", "127.0.0.4"))' \
        '", ".join("%s %d" % (a, n(lambda x, a=a: x["addr"] == a)) for a in ("127.0.0.1", "127.0.0.2", "127.0.0.3", "127.0.0.4"))'
    # Sessions still open when gcannon exits are closed with the rest of its
    # connections; one whose response was on its way may then reset
    check "fin" "$L" \
        'n(lambda x: x["end"] == "eof" and x["pending"] == 0) >= len(c) - max(2, st[-1]["open"]) and n(lambda x: x["end"] == "eof") >= sum(r["completed"] for r in s["timeline"])' \
        '"%d of %d connections ended with a FIN and nothing pending, %d reset" % (n(lambda x: x["end"] == "eof" and x["pending"] == 0), len(c), n(lambda x: x["end"] == "reset"))'
    marks="$(grep -E '^gcannon: step ' "$TMP/run.err")"
    want="gcannon: step 1 begins, 150 sessions/s
gcannon: step 1 window open, 150 sessions/s
gcannon: step 1 window closed
gcannon: step 2 begins, 300 sessions/s
gcannon: step 2 window open, 300 sessions/s
gcannon: step 2 window closed"
    if [[ "$marks" == "$want" ]]; then
        pass "marks" "$(wc -l <<<"$marks") marks, in order"
    else
        fail "marks" "$(tr '\n' '|' <<<"$marks")"
    fi
    # A session that arrives at a window's edge may connect on the other side
    check "json" "" \
        's["rates"] == [150, 300] and s["settle_sec"] == 1 and s["window_sec"] == 3 and s["requests"][0] == {"lo": 1, "hi": 4, "weight": 40} and s["think"] == [{"mean_us": 2000, "weight": 50}, {"mean_us": 20000, "weight": 50}] and s["mix"] == [60, 30, 10] and s["max_open"] == 1024 and s["p99_max_us"] is None and s["stopped"] == "end" and s["max_rate"] == 300 and s["best"] == 1 and all(x["pass"] and x["fail"] is None and x["dropped"] == 0 and abs(x["connect_us"]["samples"] - x["arrivals"]) <= 2 and len(x["per_template"]) == 3 and sum(t["responses"] for t in x["per_template"]) == x["responses"] for x in st) and d["latency_us"]["p99"] == st[1]["latency_us"]["p99"] and d["responses"] == st[1]["responses"] and len(s["timeline"]) >= 1 and set(s["timeline"][0]) == {"t", "step", "open", "arrivals", "completed", "rps", "p50_us", "p99_us"}' \
        '"%d windows, %d timeline rows, best %d" % (len(st), len(s["timeline"]), s["best"])'
else
    fail "server" "session_server.py never started"
fi

# ── keep-alive limits: the server closes after every 4th response ──
keepalive() {   # $1: name, $2: close mode, $3: think time, $4: expression on top
    if ! start_server "ka-$2-$3" --close-after 4 --close-mode "$2"; then
        fail "$1" "server never started"; return
    fi
    run_json "http://127.0.0.1:$PORT/" -c 256 -t 1 -d 2s --settle 1s --session-rate 100 \
        --session-requests 10 --think "$3"
    stop_server
    check "$1" "$TMP/ka-$2-$3.log" \
        "rc == 0 and st and all(x['pass'] and x['errors'] == {'connect': 0, 'read': 0, 'timeout': 0} and x['completed'] > 100 and abs(x['reconnects'] / x['completed'] / 2 - 1) < 0.15 for x in st) and max(x['n'] for x in c) <= 4 and abs(n(lambda x: x['n'] == 4) / n(lambda x: x['n'] == 2) / 2 - 1) < 0.1 and $4" \
        '"completed %d, reconnects %d, retried %d; server: %d connections of 4, %d of 2" % (st[0]["completed"], st[0]["reconnects"], st[0]["retried"], n(lambda x: x["n"] == 4), n(lambda x: x["n"] == 2))'
}
keepalive "close header" header 2ms 'w("retried") == [0]'
keepalive "close silent" silent 2ms 'True'
keepalive "close, no think" silent 0 'st[0]["retried"] > 0 and st[0]["retried"] == st[0]["reconnects"] and abs(st[0]["requests"] - st[0]["responses"] - st[0]["retried"]) <= 2'

if ! start_server fast; then
    fail "server" "session_server.py never started"
    exit 1
fi
FAST_PORT="$PORT"

# ── dropped: two slots for sessions of about 50 ms arriving 200 a second ──
run_json "http://127.0.0.1:$FAST_PORT/" -c 2 -t 1 -d 1s --session-rate 200 \
    --session-requests 5 --think 10ms
check "dropped" "" \
    'rc == 1 and w("fail") == ["dropped", "dropped"] and w("retry") == [False, True] and all(x["dropped"] > 50 and x["open_max"] <= 2 for x in st) and s["stopped"] == "dropped" and s["max_rate"] == 0 and s["best"] == -1' \
    '"dropped %s, exit %d" % (w("dropped"), rc)'
out="$(HOME="$TMP" "$GCANNON" "http://127.0.0.1:$FAST_PORT/" -c 2 -t 1 -d 1s --session-rate 200 \
       --session-requests 5 --think 10ms 2>/dev/null)"
if grep -q 'Sessions:   passed at no step; at 200, [0-9]* sessions found no free slot (-c)' <<<"$out" &&
   grep -q 'found no free slot (-c), measuring again' <<<"$out"; then
    pass "dropped text" "$(grep 'Sessions:' <<<"$out" | tail -1 | sed 's/^ *//')"
else
    fail "dropped text" "$(grep -E 'Sessions:|slot' <<<"$out" | tr '\n' '|')"
fi

# ── same rate: 100, 100, then 150 a second, with --settle 2s. The marks are
#    timed as they come: from the first window's close to the second's open
#    there is no settle, and from the second's close to the third's, one ──
HOME="$TMP" "$GCANNON" "http://127.0.0.1:$FAST_PORT/" -c 256 -t 1 -d 1s --settle 2s \
    --session-rate 100,100,150 --session-requests 3 --json 2>&1 >"$TMP/run.json" |
    python3 -u -c '
import sys, time
for line in sys.stdin:
    print("%.3f %s" % (time.monotonic(), line.rstrip()))' >"$TMP/marks.txt"
rc=${PIPESTATUS[0]}
gaps="$(python3 -c '
import re, sys
t = {}
for line in open(sys.argv[1]):
    at, _, text = line.partition(" ")
    m = re.match(r"gcannon: step (\d) (begins|window open|window closed)", text)
    if m:
        t.setdefault((int(m.group(1)), m.group(2)), float(at))
print("%.2f %.2f %.2f" % (t[(2, "window open")] - t[(1, "window closed")],
                          t[(2, "window open")] - t[(2, "begins")],
                          t[(3, "window open")] - t[(2, "window closed")]))' "$TMP/marks.txt" 2>/dev/null)"
read -r same begun new <<<"$gaps"
if (( rc == 0 )) && [[ -n "$gaps" ]] && ev "" 'w("rate") == [100, 100, 150] and all(w("pass"))' &&
   awk -v s="$same" -v b="$begun" -v n="$new" 'BEGIN { exit !(s < 0.3 && b < 0.3 && n > 1.7 && n < 2.6) }'; then
    pass "same rate" "between windows ${same}s at an unchanged rate, ${new}s at a new one"
else
    fail "same rate" "rc=$rc gaps (same, begun, new) = '$gaps'"
fi

# ── p99: one request at a time, 2 ms each, about 480 a second at most ──
if start_server slow --service-ms 2; then
    run_json "http://127.0.0.1:$PORT/" -c 4096 -t 1 -d 2s --settle 1s --session-rate 20,60,200 \
        --session-requests 3 --think 1ms --ramp-p99 100ms
    stop_server
    check "p99" "" \
        'rc == 0 and w("step") == [1, 2, 3, 3] and w("pass") == [True, True, False, False] and w("fail")[2:] == ["p99", "p99"] and s["stopped"] == "p99" and s["max_rate"] == 60 and s["best"] == 1 and s["p99_max_us"] == 100000 and d["latency_us"]["p99"] == st[1]["latency_us"]["p99"] and st[3]["latency_us"]["p99"] > 100000' \
        '"p99 by window %s ms, max_rate %d" % ([round(x["latency_us"]["p99"] / 1000, 1) for x in st], s["max_rate"])'
else
    fail "p99" "session_server.py never started"
fi

# ── seed: the same sessions on every run, so with one thread the server is
#    asked for the same request counts in the same order (the last few, which
#    gcannon's exit cuts short, aside) ──
seeded() {   # $1: tag, $2: seed; prints the request counts in accept order
    start_server "seed-$1" || return
    HOME="$TMP" "$GCANNON" "http://127.0.0.1:$PORT/" -c 256 -t 1 -d 1s --session-rate 300 \
        --session-requests 1-20 --think 1ms:50,3ms:50 --seed "$2" >/dev/null 2>&1
    stop_server
    python3 -c '
import json, sys
c = sorted((json.loads(l) for l in open(sys.argv[1])), key=lambda x: x["seq"])
print(" ".join(str(x["n"]) for x in c[:-20]))' "$TMP/seed-$1.log"
}
s1="$(seeded a 42)"; s2="$(seeded b 42)"; s3="$(seeded c 43)"
k=$(( $(wc -w <<<"$s1") < $(wc -w <<<"$s2") ? $(wc -w <<<"$s1") : $(wc -w <<<"$s2") ))
if (( k > 200 )) && [[ "$(cut -d' ' -f1-$k <<<"$s1")" == "$(cut -d' ' -f1-$k <<<"$s2")" &&
      "$(cut -d' ' -f1-$k <<<"$s1")" != "$(cut -d' ' -f1-$k <<<"$s3")" ]]; then
    pass "seed" "the same $k sessions with --seed 42 twice, others with 43"
else
    fail "seed" "$k sessions compared: '$(cut -c1-60 <<<"$s1")' '$(cut -c1-60 <<<"$s2")' '$(cut -c1-60 <<<"$s3")'"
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
interrupt 0.5 "http://127.0.0.1:$FAST_PORT/" -c 64 -t 1 -d 1s --settle 1s --session-rate 50 \
    --session-requests 3
rc=$?
if (( rc == 130 )) && grep -q 'nothing to report' "$TMP/intr.err"; then
    pass "ctrl-c first" "exit 130"
else
    fail "ctrl-c first" "rc=$rc $(tail -1 "$TMP/intr.err")"
fi
interrupt 3.5 "http://127.0.0.1:$FAST_PORT/" -c 64 -t 1 -d 1s --settle 1s --session-rate 50,60,70 \
    --session-requests 3 --json
rc=$?
cp "$TMP/intr.out" "$TMP/run.json"
check "ctrl-c later" "" \
    'rc == 0 and s["stopped"] == "interrupted" and s["best"] == len(st) - 1 >= 0 and s["max_rate"] == st[-1]["rate"]' \
    '"stopped %s after %d window(s), max_rate %d" % (s["stopped"], len(st), s["max_rate"])'

# ── https: needs kernel TLS and openssl for a certificate ──
ulp="$(python3 -c '
import socket
l = socket.socket(); l.bind(("127.0.0.1", 0)); l.listen(1)
c = socket.create_connection(l.getsockname())
try:
    c.setsockopt(socket.IPPROTO_TCP, 31, b"tls")   # TCP_ULP
    print("ok")
except OSError as e:
    print(e.strerror)
')"
if [[ "$ulp" != "ok" ]]; then
    printf '    SKIP  %-17s kernel TLS unavailable here (%s)\n' "https" "$ulp"
elif ! command -v openssl >/dev/null 2>&1; then
    printf '    SKIP  %-17s openssl CLI not found\n' "https"
else
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 1 \
        -subj /CN=localhost -keyout "$TMP/key.pem" -out "$TMP/cert.pem" >/dev/null 2>&1
    python3 "$HERE/tls_server.py" --cert "$TMP/cert.pem" --key "$TMP/key.pem" \
        >"$TMP/tls.out" 2>"$TMP/tls.err" &
    echo $! >>"$PIDFILE"
    for _ in $(seq 1 100); do
        grep -q '^PORT ' "$TMP/tls.out" 2>/dev/null && break
        sleep 0.05
    done
    TLS_PORT="$(awk '/^PORT /{print $2; exit}' "$TMP/tls.out")"
    run_json "https://127.0.0.1:$TLS_PORT/" -c 64 -t 1 -d 1s --session-rate 50 \
        --session-requests 1-5 --think 2ms
    check "https" "" \
        'rc == 0 and st[0]["pass"] and st[0]["completed"] > 20 and abs(st[0]["connect_us"]["samples"] - st[0]["arrivals"]) <= 2' \
        '"completed %d, connect p50 %dus" % (st[0]["completed"], st[0]["connect_us"]["p50"])'
fi

# ── nothing changes without --session-rate ──
out="$(HOME="$TMP" "$GCANNON" "http://127.0.0.1:$FAST_PORT/" -c 8 -t 1 -d 1s 2>&1)"
json="$(HOME="$TMP" "$GCANNON" "http://127.0.0.1:$FAST_PORT/" -c 8 -t 1 -d 1s --json 2>/dev/null)"
if grep -qE 'Sessions:|per step|gcannon: step' <<<"$out"; then
    fail "no sessions" "session lines printed without --session-rate"
elif grep -q '"sessions"' <<<"$json"; then
    fail "no sessions" "a sessions block in the JSON without --session-rate"
elif ! grep -q 'Req/conn:  unlimited (keep-alive)' <<<"$out"; then
    fail "no sessions" "the usual banner is missing"
else
    pass "no sessions" "output unchanged"
fi

echo
if (( failures )); then
    echo "$failures check(s) failed"
    exit 1
fi
echo "all checks passed"
