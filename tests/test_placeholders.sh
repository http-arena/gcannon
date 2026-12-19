#!/usr/bin/env bash
#
# Raw templates with several placeholders, a directory of templates, and
# --seed, against record_server.py, which logs every request it receives.
#
#   several        a template with five placeholders, one in the request line:
#                  each is substituted on every request at its fixed width,
#                  every value in its range, the two 9-digit ones independent
#   seq counters   two {SEQ} placeholders each count on their own: no value
#                  repeats, and each starts where its placeholder says (with
#                  the digits to spare: past its width a counter wraps)
#   too many       1,025 placeholders in a template are refused; 1,024 run
#   raw-dir        every regular file not starting with '.', sorted by name:
#                  a connection that reopens after each request walks them in
#                  that order; dot files and subdirectories are left out
#   per-template   64 templates keep their per-template lines and JSON, 65
#                  leave them out, and --per-tpl-latency refuses 65
#   seed           the same --seed sends the same values, run after run, and
#                  with -t 1 or -t 2; another seed or none sends others
#   arg errors     --raw with --raw-dir, an empty or missing directory, and
#                  a --seed that is not an unsigned 64-bit integer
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
pass() { printf '    ok    %-15s %s\n' "$1" "$2"; }
fail() { printf '    FAIL  %-15s %s\n' "$1" "$2"; failures=$((failures + 1)); }

# Starts record_server.py logging to $TMP/$1.log; sets $PORT and $SERVER.
start_server() {
    python3 "$HERE/record_server.py" --log "$TMP/$1.log" >"$TMP/$1.out" 2>"$TMP/$1.err" &
    SERVER=$!
    echo "$SERVER" >>"$PIDFILE"
    local _
    for _ in $(seq 1 100); do
        grep -q '^PORT ' "$TMP/$1.out" 2>/dev/null && break
        sleep 0.05
    done
    PORT="$(awk '/^PORT /{print $2; exit}' "$TMP/$1.out")"
    [[ -n "$PORT" ]]
}

stop_server() {
    kill "$SERVER" 2>/dev/null
    wait "$SERVER" 2>/dev/null
}

# gc <args...>: gcannon with its history kept out of $HOME
gc() { HOME="$TMP" "$GCANNON" "$@"; }

# make_tpl <file> <request line> <body>: a raw request whose Content-Length
# counts every placeholder at the width it is sent at
make_tpl() {
    python3 -I - "$@" <<'EOF'
import re, sys
path, line, body = sys.argv[1:4]
def width(m):
    t = m.group(1)
    return len(t.split(':')[2]) if t.startswith('RAND:') else len(t[4:])
n = len(re.sub(r'\{(RAND:\d+:\d+|SEQ:\d+)\}', lambda m: '0' * width(m), body))
with open(path, 'wb') as f:
    f.write(('%s\r\nHost: x\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n%s'
             % (line, n, body)).encode())
EOF
}

# check_log <name> <log> <python expression over R, the requests in order;
# json and re are imported, and the expression may span lines>
check_log() {
    local shown
    if shown="$(python3 -I -c '
import json, re, sys
R = [json.loads(l) for l in open(sys.argv[1])]
if not R or not eval("(" + sys.argv[2] + "\n)"): sys.exit(1)
print("%d requests" % len(R))' "$2" "$3" 2>&1)"; then
        pass "$1" "$shown"
    else
        fail "$1" "$(tail -1 <<<"$shown") | $(head -c 200 "$2" | tr '\n' ' ')"
    fi
}

echo
echo "gcannon placeholders, --raw-dir and --seed"
echo

# ── several placeholders ──
make_tpl "$TMP/several.raw" 'POST /p?k={RAND:100000000:999999999} HTTP/1.1' \
    '{"a":{RAND:100000000:999999999},"b":{RAND:10:99},"s":"{RAND:0:99999}","q":{SEQ:100000000}}'
start_server several
gc "http://127.0.0.1:$PORT/" --raw "$TMP/several.raw" -c 4 -t 2 -d 1s >"$TMP/several.txt" 2>&1
stop_server
check_log "several" "$TMP/several.log" '
all(re.fullmatch(r"POST /p\?k=[1-9]\d{8} HTTP/1\.1", r["line"]) for r in R) and
all(re.fullmatch(r"\{\"a\":[1-9]\d{8},\"b\":[1-9]\d,\"s\":\"\d{5}\",\"q\":\d{4,}\}", r["body"]) for r in R) and
sum(r["line"].split("k=")[1][:9] == str(json.loads(r["body"])["a"]) for r in R) < 3 and
len({json.loads(r["body"])["b"] for r in R}) > 50 and
any(json.loads(r["body"])["s"].startswith("0") for r in R)'

# ── two SEQ counters ──
make_tpl "$TMP/seq.raw" 'POST /seq HTTP/1.1' '{"x":{SEQ:100000000},"y":{SEQ:500000000}}'
start_server seq
gc "http://127.0.0.1:$PORT/" --raw "$TMP/seq.raw" -c 4 -t 2 -d 1s >/dev/null 2>&1
stop_server
check_log "seq counters" "$TMP/seq.log" '
(lambda X, Y: len(set(X)) == len(X) and len(set(Y)) == len(Y) and min(X) == 100000000 and min(Y) == 500000000)(
  [json.loads(r["body"])["x"] for r in R], [json.loads(r["body"])["y"] for r in R])'

# ── too many placeholders ──
python3 -I - "$TMP" <<'EOF'
import sys
d = sys.argv[1]
for name, n in (("many", 1025), ("max", 1024)):
    body = ",".join("{RAND:10:99}" for _ in range(n))
    with open("%s/%s.raw" % (d, name), "wb") as f:
        f.write(("POST /m HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n[%s]"
                 % (3 * n + 1, body)).encode())
EOF
out="$(gc "http://127.0.0.1:1/" --raw "$TMP/many.raw" -c 1 -t 1 -d 1s 2>&1)"; rc=$?
if (( rc != 0 )) && grep -qF "has more than 1024 placeholders" <<<"$out"; then
    pass "too many" "$(head -1 <<<"$out" | sed 's#.*/##')"
else
    fail "too many" "rc=$rc $(head -1 <<<"$out")"
fi
start_server max
gc "http://127.0.0.1:$PORT/" --raw "$TMP/max.raw" -c 2 -t 1 -d 1s >/dev/null 2>&1
stop_server
check_log "1024 run" "$TMP/max.log" 'all(len(r["body"].split(",")) == 1024 for r in R) and len({r["body"] for r in R}) == len(R)'

# ── raw-dir: order, and what it leaves out ──
mkdir -p "$TMP/dir/sub"
for n in c a b; do printf 'GET /%s HTTP/1.1\r\nHost: x\r\n\r\n' "$n" >"$TMP/dir/$n.raw"; done
printf 'GET /hidden HTTP/1.1\r\nHost: x\r\n\r\n' >"$TMP/dir/.hidden.raw"
printf 'GET /nested HTTP/1.1\r\nHost: x\r\n\r\n' >"$TMP/dir/sub/n.raw"
start_server dir
out="$(gc "http://127.0.0.1:$PORT/" --raw-dir "$TMP/dir" -c 1 -t 1 -r 1 -d 1s 2>&1)"
stop_server
if grep -q "Templates: 3" <<<"$out"; then
    check_log "raw-dir" "$TMP/dir.log" '[r["line"].split()[1] for r in R][:6] == ["/a", "/b", "/c", "/a", "/b", "/c"] and {r["line"].split()[1] for r in R} == {"/a", "/b", "/c"}'
else
    fail "raw-dir" "$(grep -E 'Templates|Error' <<<"$out" | head -2 | tr '\n' ' ')"
fi

# ── per-template output: kept up to 64 templates ──
for n in 64 65; do
    mkdir -p "$TMP/d$n"
    for (( i = 1; i <= n; i++ )); do printf 'GET /t%d HTTP/1.1\r\nHost: x\r\n\r\n' "$i" >"$TMP/d$n/t$(printf %03d $i).raw"; done
done
start_server pt
j64="$(gc "http://127.0.0.1:$PORT/" --raw-dir "$TMP/d64" -c 70 -t 2 -d 1s --json 2>/dev/null)"
j65="$(gc "http://127.0.0.1:$PORT/" --raw-dir "$TMP/d65" -c 70 -t 2 -d 1s --json 2>/dev/null)"
t65="$(gc "http://127.0.0.1:$PORT/" --raw-dir "$TMP/d65" -c 70 -t 2 -d 1s 2>&1)"
stop_server
n64="$(python3 -I -c 'import json,sys; d=json.loads(sys.argv[1]); print(len(d.get("per_template", [])), d["responses"] > 0)' "$j64" 2>&1)"
n65="$(python3 -I -c 'import json,sys; d=json.loads(sys.argv[1]); print(len(d.get("per_template", [])), d["responses"] > 0)' "$j65" 2>&1)"
if [[ "$n64" == "64 True" && "$n65" == "0 True" ]] && ! grep -q "Per-template" <<<"$t65" && grep -q "Templates: 65" <<<"$t65"; then
    pass "per-template" "64 templates: 64 entries; 65: none"
else
    fail "per-template" "64: $n64, 65: $n65, text: $(grep -c Per-template <<<"$t65")"
fi
out="$(gc "http://127.0.0.1:1/" --raw-dir "$TMP/d65" --per-tpl-latency -c 4 -t 1 -d 1s 2>&1)"; rc=$?
if (( rc != 0 )) && grep -qF "per-template latency takes at most 64 templates (got 65)" <<<"$out"; then
    pass "tpl-latency 65" "$(head -1 <<<"$out")"
else
    fail "tpl-latency 65" "rc=$rc $(head -1 <<<"$out")"
fi

# ── seed: the same values every run ──
printf 'GET /v?x={RAND:100000000:999999999}&y={RAND:1000:9999} HTTP/1.1\r\nHost: x\r\n\r\n' >"$TMP/seed.raw"
# seq_of <name> <gcannon args...>: each connection's first 40 values, sorted
seq_of() {
    local name="$1"; shift
    start_server "$name"
    gc "http://127.0.0.1:$PORT/" --raw "$TMP/seed.raw" -d 1s "$@" >/dev/null 2>&1
    stop_server
    python3 -I -c '
import json, sys, collections
per = collections.defaultdict(list)
for l in open(sys.argv[1]):
    d = json.loads(l)
    per[d["conn"]].append(d["line"].split("?")[1].split()[0])
print(sorted(tuple(v[:40]) for v in per.values()) if per else "none")' "$TMP/$name.log"
}
a="$(seq_of s42a -c 2 -t 1 --seed 42)"
b="$(seq_of s42b -c 2 -t 2 --seed 42)"
c="$(seq_of s43  -c 2 -t 1 --seed 43)"
d="$(seq_of none -c 2 -t 1)"
if [[ "$a" != "none" && "$a" == "$b" && "$a" != "$c" && "$a" != "$d" ]]; then
    pass "seed" "same seed same values (-t 1 and -t 2), another seed or none others"
else
    fail "seed" "42/-t1 == 42/-t2: $([[ "$a" == "$b" ]] && echo y || echo n), 42 != 43: $([[ "$a" != "$c" ]] && echo y || echo n), 42 != none: $([[ "$a" != "$d" ]] && echo y || echo n)"
fi

# ── arg errors ──
check_err() {
    local name="$1" want="$2"; shift 2
    local out rcx
    out="$(gc "$@" 2>&1)"; rcx=$?
    if (( rcx != 0 )) && grep -qF -- "$want" <<<"$out"; then
        pass "$name" "$(head -1 <<<"$out" | sed "s#$TMP#TMP#g")"
    else
        fail "$name" "rc=$rcx out=$(head -1 <<<"$out")"
    fi
}
mkdir -p "$TMP/empty"
U="http://127.0.0.1:1/"
check_err "raw and dir"   "--raw and --raw-dir cannot be combined" "$U" --raw "$TMP/seed.raw" --raw-dir "$TMP/dir" -c 1 -t 1 -d 1s
check_err "empty dir"     "holds no template files"                "$U" --raw-dir "$TMP/empty" -c 1 -t 1 -d 1s
check_err "missing dir"   "--raw-dir: cannot open"                 "$U" --raw-dir "$TMP/nope" -c 1 -t 1 -d 1s
check_err "seed letters"  "--seed takes an unsigned 64-bit integer" "$U" --seed abc -c 1 -t 1 -d 1s
check_err "seed negative" "--seed takes an unsigned 64-bit integer" "$U" --seed -1 -c 1 -t 1 -d 1s
check_err "seed too big"  "--seed takes an unsigned 64-bit integer" "$U" --seed 18446744073709551616 -c 1 -t 1 -d 1s

echo
if (( failures )); then
    echo "$failures check(s) failed"
    exit 1
fi
echo "all checks passed"
