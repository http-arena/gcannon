# Glass Cannon

[![Discord](https://discordapp.com/api/guilds/1177529388229734410/widget.png?style=shield)](https://discord.com/invite/H84B5ZqDXR)

High-performance load generator built on Linux io_uring. Supports HTTP/1.1, WebSocket and HTTPS (TLS 1.3 over kernel TLS).

## [Http Arena](https://www.http-arena.com/) official Http/1.1 load generator

## Install

```bash
# Requires liburing-dev and libssl-dev (OpenSSL 3)
git clone https://github.com/MDA2AV/gcannon.git && cd gcannon
make
sudo cp gcannon /usr/local/bin/
```

## Quick Start

```bash
# HTTP benchmark
gcannon http://localhost:8080/ -c 512 -t 8 -d 10s

# HTTP with pipelining
gcannon http://localhost:8080/ -c 512 -t 8 -d 10s -p 16

# WebSocket echo
gcannon http://localhost:8080/ws --ws -c 512 -t 8 -d 10s

# HTTPS (TLS 1.3)
gcannon https://localhost:8443/ -c 512 -t 8 -d 10s

# Raw request files (multiple templates)
gcannon http://localhost:8080 --raw get.raw,post.raw -c 256 -t 4 -d 5s
```

## Options

| Flag | Default | Description |
|------|---------|-------------|
| `<url>` | required | Target URL (`http://` or `https://`) |
| `-c` | 100 | Total connections |
| `-t` | 1 | Worker threads |
| `-d` | 10s | Duration (`5s`, `1m`) |
| `-p` | 1 | Pipeline depth (max 64) |
| `-r` | unlimited | Requests per connection (reconnects after N) |
| `-s` | 200 | Expected HTTP status code |
| `--raw` | | Comma-separated raw request files |
| `--raw-dir` | | Every regular file in this directory whose name does not start with `.`, sorted by name, one template each (up to 65,536). Instead of `--raw`. See [Thousands of templates](#thousands-of-templates---raw-dir) |
| `--seed` | | Seed the placeholders' random values (an unsigned 64-bit integer): with the same seed, a connection sends the same values on every run. With `--session-rate` it also fixes each thread's arrivals and what its sessions draw, for a given `-t` |
| `--ws` | | WebSocket echo mode |
| `--ws-msg` | `hello` | WebSocket message payload |
| `--tui` | | TUI mode: progress bar, live sparkline, colored results |
| `--json` | | JSON output mode: machine-readable results, no banner or progress |
| `-b` | 10 | Histogram buckets in TUI mode (adaptive, max 100) |
| `--recv-buf` | 4096 | Receive buffer size in bytes (min 512). Each worker allocates 4096 buffers of this size. Larger values suit big responses; smaller values save memory. |
| `--cqe-latency` | | Measure latency at CQE arrival instead of after response parsing |
| `--per-tpl-latency` | | Per-template latency histograms (with `--raw` and 2 to 64 templates) |
| `--rate` | closed loop | Fixed total request rate (req/s), paced per connection; latency counts from each request's scheduled time. Needs `-p 1` and no `-r`. See [Fixed-rate mode](#fixed-rate-mode---rate) |
| `--no-catch-up` | | With `--rate`: a connection that falls behind sends for its latest slot only and skips the ones it missed, instead of sending them back to back. Not with `--ramp-up` |
| `--addr-span` | 1 | Spread connections over N consecutive IPv4 addresses from the target's (`127.0.0.1`, `.2`, ...): one source address holds at most ~64K connections to one destination |
| `--connect-limit` | all at once | First connection attempts in flight per thread, over `https://` until the TLS handshake is done; each one that finishes starts the next |
| `--warmup-max` | 10s | Longest the warmup waits for connections to settle before measuring anyway |
| `--settle` | 0 | How long the load keeps running after every connection is up before the window opens |
| `--ramp-p99` | | Grow the connections a step at a time until p99 goes over this latency (`5ms`, `500us`, `1.5s`); `-c` is the ceiling, `-d` each step's window. With `--session-rate`, the p99 each window must stay within. See [Ramp to a p99 threshold](#ramp-to-a-p99-threshold---ramp-p99) |
| `--ramp` | `-t` | The first step's connection count (with `--ramp-p99`), or the active connections opened before the ramp (with `--ramp-up`) |
| `--ramp-step` | `x2` | How the steps grow: `x<factor>` multiplies, `+<n>` adds (with `--ramp-p99`) |
| `--ramp-tries` | 2 | The windows a step may take, 1 to 10 (with `--ramp-p99` or `--session-rate`): one that fails is measured again until it passes or runs out, and with `--ramp-p99` the last step, at `-c`, takes them all. The results are the best passing window; with `--session-rate`, the passing window of the last step that passed |
| `--idle` | | Part of `-c` (a count, or a share like `90%`) that opens, sends one request and is then left alone. See [Idle connections](#idle-connections-and-a-timed-ramp---idle---ramp-up) |
| `--ramp-up` | | Open the connections beyond `--ramp` evenly over this long, inside the measured window (`2m`). Needs `--ramp` |
| `--skew` | | After a window with every connection busy, quiet the connections of this share of the server's CPUs (`50%`) and measure again. The server must be on this host. See [Uneven load](#uneven-load-over-the-servers-cpus---skew) |
| `--skew-keep` | | Instead of `--skew`'s share: the number of the server's CPUs that keep their load, all the others going quiet |
| `--skew-active` | all theirs | Exactly this many connections stay busy, spread evenly over the CPUs that keep their load (with `--skew` or `--skew-keep`); the run fails if those CPUs hold fewer |
| `--skew-cost` | | With `--rate` and two `--raw` requests: nothing goes quiet, and the second request moves instead. `--skew-active` connections send it, spread over the server's CPUs until the skew and on the CPUs kept after it. See [Uneven cost](#uneven-cost-over-the-servers-cpus---skew-cost) |
| `--skew-settle` | 10s | How long after the connections go quiet the second window opens (with `--skew` or `--skew-keep`) |
| `--skew-cpus` | all | The server's CPUs, as a list like `0-31,64-95` (with `--skew`): readings of the CPU that answered a connection that name any other are left out |
| `--session-rate` | | Sessions that come and go instead of a fixed fleet: new sessions a second for each step, comma-separated (`640,1590,2540`). Each step runs `--settle`, then a `-d` window; `-c` is the most open at once. Needs `--session-requests`. See [Sessions](#sessions---session-rate) |
| `--session-requests` | | The requests a session sends: `n:w` (exactly n, weight w) and `lo-hi:w` (any of lo to hi alike), comma-separated (`1-9:20,25:15,26-99:25`); a weight left out is 1 |
| `--session-think` | 0 | The time from a response to the session's next request: exponential with this mean (`250ms`), or a weighted mix of such (`10ms:50,2s:50`); 0 is none |
| `--session-mix` | even | A weight for each template (`80,15,4,1`): a session draws one when it arrives and sends only that |
| `--version` | | Print the version and exit |
| `--clear-history` | | Clear saved run history and exit |

## Dynamic Placeholders

Raw request templates support `{RAND:min:max}` and `{SEQ:start}` placeholders that are substituted per-request at send time. This enables CRUD benchmarks where each request targets a different database row.

### `{RAND:min:max}` — random number in range

Each request gets a random value between `min` and `max` (inclusive). Uses a per-connection xorshift64 PRNG — zero cross-thread contention.

```http
GET /items/{RAND:1:100000} HTTP/1.1
Host: localhost:8080

```

At runtime: `/items/042357`, `/items/089124`, `/items/000017`, ...

### `{SEQ:start}` — globally incrementing counter

Each request gets a unique, monotonically increasing value starting at `start`. Uses a shared atomic counter across all threads — every request gets a different ID, guaranteed.

```http
POST /items HTTP/1.1
Host: localhost:8080
Content-Type: application/json
Content-Length: 72

{"id":{SEQ:100001},"name":"Bench","category":"test","price":100,"qty":50}
```

At runtime: `"id":100001`, `"id":100002`, `"id":100003`, ... (never repeats)

The width of the emitted value equals `digits(start)`, so the counter can grow within that digit band without changing Content-Length. Pick a `start` with enough digits to cover the expected number of increments — e.g. `{SEQ:10000001}` supports ~89M increments with 8-digit width. Starting near a power of ten (e.g. `{SEQ:999995}`) is not recommended, since the counter will quickly roll past the width.

### How it works

- `{RAND}` values are **zero-padded** to `digits(max)`, keeping Content-Length stable. Safe for URL path segments; avoid placing `{RAND}` inside a JSON number field unless `min` and `max` share the same digit count, since leading zeros are invalid JSON numbers per RFC 8259.
- `{SEQ}` values are written at `digits(start)` width — no leading zeros, so `{SEQ:start}` is safe inside JSON number fields.
- `{RAND}` uses per-connection state — no atomic operations, no lock contention
- `{SEQ}` uses a single `atomic_fetch_add` per request — ~10 ns overhead
- **Up to 1,024 placeholders per template**, anywhere in it, the request line included. Each is substituted on every request with a value of its own: two `{RAND}`s draw two numbers, and every `{SEQ}` keeps its own counter. More than 1,024 is refused
- A template with placeholders is copied to a per-connection scratch buffer before each send, and every placeholder overwritten there. A template without any is sent as it is, never copied
- **`--seed <n>`** makes the `{RAND}` values repeatable: each connection's generator starts from the seed and the connection's index alone (not its thread, nor the clock), so a connection sends the same values on every run with the same seed, whatever `-t` is. Without it, the clock goes into the mix and every run differs

### CRUD example

```bash
gcannon http://localhost:8080 \
  --raw crud-read.raw,crud-read2.raw,crud-update.raw,crud-create.raw,crud-delete.raw \
  -c 512 -t 64 -d 5s
```

Where:
- `crud-read.raw`: `GET /crud/{RAND:1:100000}` — reads random existing rows
- `crud-update.raw`: `PUT /crud/{RAND:1:50000}` — updates random rows (first half)
- `crud-create.raw`: `POST /crud` with `{SEQ:100001}` in body — creates unique rows
- `crud-delete.raw`: `DELETE /crud/{RAND:50000:100000}` — deletes random rows (second half)

Each request hits a different ID. No contention, no exhaustion, no 404 storms.

### Thousands of templates (`--raw-dir`)

```bash
# 4,096 request bodies, each with its own random values on every request,
# the same values on every run
gcannon http://127.0.0.1:8080 --raw-dir bodies/ -c 4096 -t 64 -d 15s -r 25 --seed 12345
```

`--raw-dir` loads every regular file in the directory whose name does not start with `.`, sorted by name in byte order, one template each: the same templates in the same order on any machine. It takes up to 65,536, and can't be combined with `--raw`. Connections take them as they take `--raw`'s: connection *g* starts on template *g* mod the count, and moves to the next each time it reopens (with `-r`, after its last request).

A run with that many templates is one workload over many bodies, so nothing is reported per template once there are more than 64: the `Per-template` lines and `--json`'s `per_template` are left out, and `--per-tpl-latency` is refused (each template's histogram is ~234 KB a thread).

## Modes

### HTTP (default)

Sends pipelined HTTP/1.1 requests. Supports keep-alive and short-lived connections.

```bash
# Keep-alive (max throughput)
gcannon http://localhost:8080/json -c 1024 -t 16 -d 10s -p 16

# Short-lived connections (reconnect after 100 requests)
gcannon http://localhost:8080/ -c 512 -t 8 -d 10s -r 100

# Multiple request templates (round-robin on reconnect)
gcannon http://localhost:8080 --raw get.raw,post.raw,upload.raw -c 256 -t 4 -d 5s -r 5

# Larger recv buffers for big responses
gcannon http://localhost:8080/ -c 512 -t 8 -d 10s --recv-buf 16384
```

### WebSocket

Upgrades each connection to WebSocket via HTTP/1.1, then sends/receives echo frames.

```bash
gcannon http://localhost:8080/ws --ws -c 4096 -t 64 -d 5s -p 16

# Custom message
gcannon http://localhost:8080/ws --ws-msg '{"type":"ping"}' -c 256 -t 8 -d 5s
```

### Fixed-rate mode (`--rate`)

```bash
# 250K req/s spread over 1M keep-alive connections: one request per
# connection every 4s, the fleet spread over 127.0.0.1-127.0.0.32
gcannon http://127.0.0.1:8080/ -c 1000000 -t 64 -d 20s \
    --rate 250000 --addr-span 32 --connect-limit 512 --warmup-max 3m
```

Every other mode sends the next request as soon as the last response arrives, so it answers "how fast can this server go". `--rate` holds the rate fixed instead and answers "what does this load cost, and how long does a request wait":

- **Each connection has its own schedule, on one shared clock.** The interval is connections / rate. Each thread spreads its connections evenly over the whole interval, with the threads' slots interleaved, so the fleet sends evenly spread instead of in waves however long it takes to connect, and no thread ever carries more than its share of the rate. A connection starts at its first slot after it is up.
- **Latency counts from the scheduled time** (coordinated-omission correction). A server that stalls makes every request scheduled during the stall wait, and each one is charged its wait: a 400 ms stall in a 3 s run at 2,000 req/s puts p90 above 100 ms, where timing from the send would only charge the requests already on the wire.
- **A late schedule is caught up, not reset.** A connection that fell behind - its response was slow, or it was reconnecting - sends its owed requests back to back, each still timed from its own slot.
- **`--no-catch-up` drops what a connection missed instead.** When an answer comes more than an interval late, the connection sends for its latest slot at once, timed from that slot, and skips the ones before it: it never owes more than one request, so a server that falls behind on some connections doesn't get their backlog back in a burst once it recovers. `Schedule:` and the `rate` block (`skipped`) count the slots skipped. Against `tests/rate_server.py` stalling 400 ms, 2,000 req/s over 100 connections for 3 s sends about 6,000 requests caught up, and with `--no-catch-up` about 5,400, with about 600 skipped.
- **Sends go out on time.** The event loop sleeps exactly until the next send is due, with the thread's timer slack set to 1 ns, so a request leaves within tens of microseconds of its slot. `Schedule:` reports the largest gap seen.

Output adds three lines (and a `rate` block plus `connections_active` in `--json`). From 20,000 connections at 5,000 req/s over four addresses, against an actix server:

```
  50008 requests in 10.00s, 50008 responses
  Throughput: 5.00K req/s
  ...
  Rate:       target 5000 req/s, achieved 5000 (100.00%)
  Schedule:   50008 paced sends, 0 more than 1ms late, max lag 765us
  Active:     20000 of 20000 connections open at the end
```

On stderr, `--rate` prints `gcannon: warmup done, measuring for <N>s` when the window opens and `gcannon: measurement done` when it closes, before any connection is torn down, so a wrapper can sample something else (a server's cgroup CPU, say) over exactly the measured window.

A large fleet needs `--addr-span` (one source address holds ~64K connections to one destination, so a server listening on `0.0.0.0` takes a million spread over 32 loopback addresses), `--connect-limit` (a million SYNs at once overflow any listen backlog, and every retry costs seconds; over `https://` a connection counts until its handshake is done, so a server is never handed more handshakes than it finishes, which would wait past its handshake timeout and be closed), and a `--warmup-max` long enough to open them all. `--settle` then keeps the load running a while longer before the window opens (stderr: `gcannon: all connections up, settling for <N>s`): a server that has just accepted millions of connections can still be working through its accept backlog, or collecting garbage for the first time, and the window should measure what comes after.

When the window closes, every worker closes its own connections before gcannon exits, all workers at once, so the fleet is gone by the time gcannon returns (5 million held connections were otherwise left to the kernel, which closed them one at a time for minutes after exit). A run that follows straight away, or a server stopped right after, finds no half-closed fleet in the way. The teardown is not part of the window: `elapsed_sec` ends when the last worker stopped counting.

### Ramp to a p99 threshold (`--ramp-p99`)

```bash
# From 64 connections, doubled every step, until p99 goes over 5 ms or the
# fleet reaches 8192; each step measures for 5s
gcannon http://localhost:8080/ -t 8 -c 8192 -d 5s --ramp 64 --ramp-p99 5ms

# How many connections a server holds: from 1024, 50K more every step, each
# connection sending one request every 4 s (--rate is the rate at -c), until a
# step's connections fail, its p99 goes over 100 ms, or the fleet reaches a million
gcannon http://127.0.0.1:8080/ -t 64 -c 1000000 -d 10s --ramp 1024 --ramp-step +50000 \
    --ramp-p99 100ms --rate 250000 --addr-span 32 --connect-limit 512 --warmup-max 60s
```

`--ramp-p99` finds how many connections a server takes before its p99 goes over a threshold. The fleet grows a step at a time and stays open in between. Each step opens its new connections, waits until they are up (like the warmup, within `--warmup-max`, then `--settle`), measures one `-d` window, and checks it. The ramp stops at the first step that fails, or at `-c`.

- **Steps.** `--ramp <n>` is the first step's connection count (one per thread by default). `--ramp-step x2` (the default) multiplies it each step, `+256` adds to it. `-c` is the last step.
- **With `--rate`, every connection keeps its pace.** `--rate` is the rate at `-c`: each connection sends one request every `-c / --rate` seconds, so a step of n connections offers n / c of the rate, and grows it as the fleet does. The connections a step has open are always the first ones, and their send slots are mirrored indices (0, 1/2, 1/4, 3/4 ...) of the interval, so any step's lie evenly over it rather than bunched at its start. The results describe the step they report, so their `Rate:` line (and `--json`'s `rate` block) compares it with that step's share of the rate, not with the rate at `-c`.
- **p99 once per step, not per request.** Workers record latencies into their histograms as in any other run. As a window closes, each worker copies its stats out from its own thread, and main merges the copies and works out p99 from them. The per-request path doesn't change.
- **What fails a step.** Its p99 is over the threshold, or:
  - connections could not get a socket (`ulimit -n`);
  - not all of them were set up within `--warmup-max`;
  - the server closed connections, which gcannon then reopened (not counted with `-r`, where gcannon closes them itself): a server out of file descriptors or memory often accepts and closes what it can't keep;
  - there were no responses;
  - a connection waited the whole window on a request the server never answered;
  - responses had an unexpected status (`-s`);
  - there were connect or read errors.

  The unanswered-request check is there because a closed loop sends nothing more on a connection that is waiting. A server that never answers some connections (a full accept queue, say) leaves no latency sample for them, while the ones it does answer keep p99 low.
- **A failing step is measured again**, straight away, up to `--ramp-tries` windows in all (2 by default), and passes if one of them does. One noisy window doesn't end the ramp, nor one taken while the server is still settling after the step's new connections (a runtime with a garbage collector, say). This doesn't apply when connections lost their sockets, since they never get them back.
- **The last step, at `-c`, takes every window**, whether or not the first passes, so the results never rest on one window either: they are the best passing window (the lowest p99) of the last step that passed.
- **Doubling brackets the answer.** The limit lies between the last step that passed and the one that failed. To narrow it, run again from the passing count with `+n` steps.

The step table prints as the ramp goes (on stderr with `--json`), and stderr marks each window's edges, `gcannon: step 3 window open, 101024 connections` and `gcannon: step 3 window closed`, for a harness that reads the server's own counters (CPU, memory) over exactly the windows measured. Below it come the results, those of the best window of the last step that passed (or of the last window, if none did), and then a line that sums up. Here it runs against `tests/ramp_server.py --service-ms 2`, which answers one request at a time in 2 ms each, so p99 grows by about 2 ms per connection:

```
  Ramp:      from 1 connection, x2 per step, while p99 stays within 12.00ms

     Conns      Req/s       p50       p90       p99     p99.9
         1        474    2.11ms    2.14ms    2.25ms    2.34ms
         2        472    4.22ms    4.28ms    4.35ms    4.52ms
         4        472    8.45ms    8.56ms    8.78ms    9.06ms
         8        473   16.80ms   17.00ms   17.30ms   17.40ms   p99 over 12.00ms, measuring again
         8        473   16.80ms   17.00ms   17.50ms   17.70ms   p99 over 12.00ms

  Thread Stats   Avg      p50      p90      p99    p99.9
    Latency   8.45ms   8.45ms   8.56ms   8.78ms   9.06ms
  ...
  Ramp:       held p99 within 12.00ms up to 4 connections (p99 8.78ms); at 8, p99 over 12.00ms
```

`--json` describes that same step and adds a `ramp` block listing every window measured. From a run like the one above:

```json
  "ramp": {
    "p99_max_us": 12000,
    "max_connections": 4,
    "stopped": "p99",
    "best": 2,
    "steps": [
      {"connections": 1, "set_up": 1, "active": 1, "elapsed_sec": 1.000, "responses": 479, "rps": 479.00, "latency_us": {"p50": 2079, "p90": 2121, "p99": 2177, "p999": 2230, "samples": 479}, "errors": 0, "unexpected": 0, "silent": 0, "dead": 0, "dropped": 0, "retry": false, "pass": true},
      ...
      {"connections": 8, "set_up": 8, "active": 8, "elapsed_sec": 1.000, "responses": 478, "rps": 477.93, "latency_us": {"p50": 16600, "p90": 16800, "p99": 16900, "p999": 17000, "samples": 478}, "errors": 0, "unexpected": 0, "silent": 0, "dead": 0, "dropped": 0, "retry": true, "pass": false, "fail": "p99"}
    ]
  }
```

`stopped` is the failing step's reason (`p99`, `errors`, `status`, `silent`, `responses`, `dropped`, `setup` or `sockets`), `ceiling`, or `interrupted` after Ctrl-C. `max_connections` is 0 when no step passed, and the exit code is then 1. `best` is the index in `steps` of the window the results describe, -1 when none passed.

Without `--rate`, the answer is the concurrency at which p99 holds in a closed loop, where every connection always has a request in flight. A stall there delays only the requests already sent, so it weighs less in p99 than it would for an open stream of requests. With `--rate` the steps are such a stream, and the answer is how many connections the server holds at that pace. `--tui` can't be combined with `--ramp-p99`.

### Idle connections and a timed ramp (`--idle`, `--ramp-up`)

```bash
# 1M connections, 900K of them idle. 4000 active ones first; the rest of both
# opened evenly over 2 minutes, at a fixed 100K req/s throughout
gcannon http://127.0.0.1:8080/ -c 1000000 -t 64 -d 5m --rate 100000 \
    --idle 90% --ramp 4000 --ramp-up 2m --addr-span 128 --connect-limit 512
```

A server holds far more connections than it serves at once, and has to shed the ones that have gone quiet. `--idle` makes part of `-c` those connections: each one connects, sends one request, reads the response, and is then left alone. Nothing is sent on it again, and it is never reopened. Keep-alive timeouts, `limit_conn`-style limits and anything else the server does to its idle connections then shows in the report:

```
  Idle:       160 asked for, 160 opened, 160 answered, 0 failed
              first response p50 71us, p99 277us
              160 closed by the server (first after 2.0s idle, median 2.0s, last 2.0s), 0 still open at the end
```

- **`--idle`** takes a count or a percentage of `-c`. What is left of `-c` carries the load, and has to be at least `-t`. The idle connections' single requests and responses are counted apart: the results, the latency and the exit code are the active connections'.
- **`--ramp-up <duration>`** opens the connections over time. It runs inside the measured window (`-d` can't be shorter). `--ramp <n>` of the active connections open first, in the warmup, which waits for them (then `--settle`); once the window opens, the rest of the active ones and every idle one open evenly over the duration. Without `--ramp-up`, the idle connections open all at once when the window does.
- **`--rate` holds the total.** The active connections come and go with the ramp, so with `--ramp-up` each thread paces its share of the rate itself, and gives every request due to whichever of its active connections has been free the longest. The rate is the same with 4,000 connections open as with 100,000. Latency counts from the request's scheduled time, as with any `--rate`. Without `--rate`, the active connections send as fast as they can.
- **A line for each interval** says how many connections are open, how many idle ones have been opened and closed so far, and the active connections' rate and latency in it. Against `tests/idle_server.py --idle-timeout 2`, `-c 200 -t 2 -d 8s --rate 500 --idle 80% --ramp 8 --ramp-up 4s`:

```
     Time    Active      Idle    Opened    Closed      Req/s       p50       p99     p99.9
     1.0s        16        40        40         0        499      17us     144us     199us
     2.0s        24        80        80         0        500      20us     328us   12.50ms
     3.0s        32        80       120        40        500      19us      99us     115us
     4.0s        40        80       160        80        500      20us     109us     129us
     5.0s        40        40       160       120        500      19us      76us     103us
     6.0s        40         0       160       160        499      19us      82us      94us
```

  Opened and Closed count the idle connections over the whole run, Idle those open now. Then `Phases:` gives the rate and latency while the connections open and after it.
- **Only what outlasts the server's timeout is shed.** A run or a ramp shorter than it ends with every idle connection still open. The report says how many, and how long each shed connection had been idle.
- **Failures are counted, not retried.** A connection that can't connect, or whose request is never answered, is in `failed` or "still waiting for their response". A server that sends something on an idle connection, such as a 408 before closing it, is in "sent data nobody asked for".
- **Ports.** Past half the ephemeral range (`net.ipv4.ip_local_port_range`, 28K ports on a default Linux), the kernel scans for a free port for each new connection to the same address, which costs a few hundred microseconds each and delays whatever else the thread is doing. Spread a large fleet with `--addr-span` so that no address has more than about 14K connections. `ulimit -n` has to cover `-c`.
- `--json` adds `idle`, `ramp_up`, `phases` and `timeline`; the interval lines go to stderr.

`--idle` can't be combined with `--ws`, `--tui` or `--ramp-p99`, and `--ramp-up` can't with `--ws`, `--tui` or `--ramp-p99`.

### Uneven load over the server's CPUs (`--skew`)

```bash
# 8192 connections. After 5 s, a 10 s window with all of them busy; then the
# connections of half the server's CPUs (0-31 and 64-95) go quiet, and 10 s
# later a second window
gcannon http://127.0.0.1:8080/ -c 8192 -t 64 -d 10s --settle 5s --skew 50% --skew-cpus 0-31,64-95
```

Many servers run one event loop per CPU and keep a connection on the loop that accepted it. An even load keeps every loop busy. When it isn't even, a loop whose connections have gone quiet can't take work from one that still has some, and its CPU sits idle. `--skew` makes the load uneven on purpose and measures what that costs. Against `tests/skew_server.py --procs 4` (one process pinned to each of four CPUs, two cores' worth), `-c 64 -t 2 -d 2s --skew 50% --skew-settle 1s`:

```
  Skew:       2 of 4 server CPUs quiet: 35 of 64 connections
              CPU readings agree 100%; 0 quiet connections closed by the server
              even 296.77K req/s (p99 482us), skewed 0.82 of it
```

- **Two windows of `-d`.** In the first, every connection is busy (closed loop). Then the connections of a share of the server's CPUs go quiet: nothing more is sent on them, and they stay open. `--skew-settle` later (10 s by default) the second window runs on the rest. The results are the second window's. The `Skew:` lines give the first window's rate and the ratio between them.
- **Which CPU serves a connection.** Over loopback the kernel takes a packet in on the CPU that sent it, so `SO_INCOMING_CPU` on gcannon's socket names the CPU the server's thread was on when it wrote the last response. gcannon reads it 16 times for each connection, a couple of response times apart, and places the connection on the CPU named most often. A connection stays with one server thread, so the connections of a thread end up together as long as the thread mostly stays on one CPU, which a busy thread does. A server that gives requests to whichever thread is free scatters its connections at random, and their readings seldom agree.
- **Whole CPUs go quiet**, with every connection placed on them. The CPUs that keep their load are those holding the most connections, spread over as many cores as there are, one SMT sibling of each first, so a server whose threads are pinned ends up where one the scheduler places does. A runtime that spreads its work over its threads gets its connections placed unevenly, and the CPUs that hold the most are the ones that can carry `--skew-active`.
- **`--skew-keep <n>` and `--skew-active <n>` make every run the same.** A share of the CPUs rounds differently for a server that shows up on fewer of them, and the connections on a CPU depend on how many threads share the load. `--skew-keep 2` keeps exactly two CPUs (on two cores), whatever the server; `--skew-active 1024` keeps exactly 1,024 connections busy, 512 on each, taken in a shuffled order so that they are spread over gcannon's threads. If a CPU holds fewer than its half, the other makes up the difference; if both together hold fewer, the run fails rather than use a third.
- **Only connections placed on a CPU that keeps its load stay busy.** One with no reading, one reopened during the readings, and those on a CPU with under a quarter of the median CPU's connections (a stray reading rather than a CPU of the server's) go quiet too, so every server keeps the same share of its connections busy, wherever its readings fall. The `Skew:` line counts them among the quiet ones as `not placed`.
- **Once the connections go quiet, gcannon opens none.** A connection the server closes from then on, quiet or busy, is gone for the rest of the run and counted: reopened, it would land on whichever thread the kernel picks. A server that closes busy ones is left with fewer to serve, and `busy_closed_by_server` says how many. Until then, closed connections are reopened as on any run.
- **The server has to be on this host,** reached over loopback, with Receive Packet Steering off for `lo` (`/sys/class/net/lo/queues/rx-0/rps_cpus` all zeros, the default). Otherwise the readings would name the wrong CPU, so gcannon refuses to run.
- **`--skew-cpus <list>` names the server's CPUs** (`0-31,64-95`), when it has CPUs of its own. A reading can name one of gcannon's CPUs: a response the kernel sent while it was handling one of gcannon's packets there, such as an ACK that let it go. With the list, readings that name any other CPU are left out. Without it, every reading counts.
- **stderr marks both windows**: `gcannon: even window open`, `gcannon: even window closed`, then `gcannon: skew: ...` once the connections have gone quiet, and `gcannon: skewed window open` and `gcannon: skewed window closed`, so that a wrapper can read the server's own counters, its CPU say, over exactly each window.
- `--json` adds a `skew` block: the CPUs found and made quiet, the connections made quiet and those not placed, how often the readings agreed, the first window's rate and latency, and `ratio`, the second window's rate over the first's.

`--skew` can't be combined with `--rate` (`--skew-cost` aside, which needs it), `--idle`, `--ramp-p99`, `--ramp-up`, `--ws`, `--tui`, `-r` or `https://`.

### Uneven cost over the server's CPUs (`--skew-cost`)

```bash
# 64000 connections at 4 req/s each. 1024 of them send GET /spin, a request that
# keeps the server's thread busy for 1 ms, and the rest the GET. After a 10 s
# window, the 1024 are connections of just 2 of the server's CPUs, and 10 s
# later a second window
gcannon http://127.0.0.1:8080/ --raw get.raw,spin.raw -c 64000 -t 64 -d 10s --rate 256000 \
    --settle 5s --skew-keep 2 --skew-active 1024 --skew-cost --skew-cpus 0-31,64-95
```

`--skew` takes the load off most of the server's CPUs: a loop left with nothing to do is easy to see, and a server that counts each thread's requests can tell which to unload. Requests don't all cost the same, though. `--skew-cost` keeps every connection sending at its `--rate` and moves the costly request instead, so every thread is still offered the same number of requests a second, but two of them get the costly ones. A server that balances on the time its threads spend working moves connections off those two; one that balances on request counts sees nothing to fix, and the two fall behind. Against `tests/skew_server.py --procs 4`, `--raw first.raw,second.raw -c 64 -t 2 -d 1s --rate 640 --skew-keep 2 --skew-active 16 --skew-cost --skew-settle 1s`, where `second.raw` is `GET /spin?us=200`:

```
  Skew:       16 of 64 connections, on 2 of 4 server CPUs, took the second request
              CPU readings agree 100%; 0 connections closed by the server
              even 639 req/s (p99 279us), skewed 1.00 of it
              first request:  even 1.00 of its rate (p99 97us), skewed 1.00 (p99 84us)
              second request: even 1.00 of its rate (p99 294us), skewed 1.00 (p99 289us)
```

- **Two `--raw` requests.** Until the skew, exactly `--skew-active` connections send the second, picked by a fixed permutation of the connections so that they fall on the server's CPUs at random, and every other connection sends the first. At the skew, `--skew-active` connections placed on the CPUs kept (`--skew-keep`'s, or those `--skew`'s share leaves) take the second, the ones that sent it before go back to the first, and nothing goes quiet. The work offered stays the same; only where it lands changes.
- **It needs `--rate`.** In a closed loop every thread of the server is always busy, so none has time to take work from another.
- **The readings run in a closed loop.** At a pace that leaves the server room to spare, threads it hasn't pinned move from CPU to CPU, and a reading would name no thread. So for the readings every connection sends again on each response, as without `--rate`, and each busy thread stays on its CPU. Every connection sends the first request meanwhile: the second one in a closed loop would take a CPU for each connection that sends it, and a runtime that then answers the others too seldom would leave them unplaced. Then every connection goes back to its own schedule from its next slot, owing nothing, and the `--skew-active` ones on the CPUs kept take the second request. stderr marks it: `gcannon: closed loop for the readings`.
- **Each request's share of its rate.** The `Skew:` lines give each request's responses in both windows over what the window offered it (its connections, times their rate, times the window), and its p99, measured from when each request was due, as always with `--rate`. A server that falls behind on two CPUs answers fewer of the second request, and later.
- `--json` adds a `cost` block to `skew`: `cpus_switched`, `connections_switched`, and `even` and `skewed`, one entry for each request with `responses`, `ratio`, `p50_us`, `p99_us` and `p999_us`. `cpus_quiet` and `connections_quiet` are 0, and every connection the server closed counts in `busy_closed_by_server`.

### Sessions (`--session-rate`)

```bash
# Sessions arriving at 640, then 1590, then 2540 a second, each step settling
# for 60 s and then measured for 30 s, up to 524288 open at once. A session
# sends 1 to 200 requests, waits a think time after each response (half of
# them short, like a page fetching its assets, half long, like a person
# reading), and sends one of four requests all its life
gcannon http://127.0.0.1:8080/ --raw home.raw,list.raw,search.raw,checkout.raw \
    -c 524288 -t 64 -d 30s --settle 60s --session-rate 640,1590,2540 \
    --session-requests 1-9:20,10-24:20,25:15,26-99:25,100:15,101-200:5 \
    --session-think 10ms:50,2s:50 --session-mix 80,15,4,1 --ramp-p99 1s --addr-span 32
```

Every other mode opens a fleet of connections and keeps it for the whole run. A server in use sees clients come and go instead: connections keep arriving, each lives for its own number of requests, and some clients' requests cost far more than others'. A server that keeps each connection on the thread that accepted it can end up with its busiest clients on a few of its threads; one that moves work between threads evens them out. `--session-rate` sends that traffic.

- **A session is one client on one connection.** It connects when it arrives and sends its first request at once. After each response it waits its think time, then sends the next, one request in flight at a time. After its last response it closes the connection (a FIN, not a reset) and is gone. Sessions keep arriving on their own; one that has ended is never reopened.
- **Arrivals are a Poisson process** at each step's rate, split evenly over the threads. The steps run back to back and the arrivals never stop or pause between them: each step runs `--settle` (not measured, while the number of open sessions grows to its new level), then its `-d` window. A rate may repeat, `...,5720,5720,5720`, for several windows at the top: a long hold. A step at the same rate as the one before skips `--settle` (its sessions are already open) and opens its window at once.
- **A session draws what it is when it arrives:** how many requests from `--session-requests` (`25:15` is exactly 25, with weight 15; `26-99:25` any of 26 to 99 alike, with weight 25), which template from `--session-mix` (a weight each, even without it; at most 64 templates), and after each response a think time from `--session-think` (exponential with the mean given, or a weighted mix of such: `10ms:50,2s:50`). A template's `{RAND}` placeholders still vary per request.
- **`-c` is the most sessions open at once**, split over the threads. A session that arrives when every slot of its thread is taken is dropped and counted, and the window fails. A slot is about 3.5 KB, all of them allocated as the run starts: `-c 524288` is about 1.8 GB.
- **Latency counts from when a request was due**: the first from the session's arrival, so its connect time is in it, as a user would see it; each later one from the end of its think time. A send gcannon itself made late counts its delay too, as with `--rate`. `--json` also gives each window's connect time (`connect_us`): from a session's arrival until its connection is up (and keyed, over `https://`).
- **A server that closes a session's connection** (an idle timeout, a keep-alive limit) costs the session a new one, made when its next request is due, the way a browser does it. A request in flight on a connection that closes before any of its response came back is sent again at once on a new one if its method is idempotent (GET, HEAD, OPTIONS, TRACE, PUT, DELETE), as RFC 9112 §9.3.1 allows; `retried` counts those, and `reconnects` every new connection, the retries' included. A request lost a second time, a response cut off partway, or a lost request of another method (a POST) is a read error, and the session is given up (`failed`, like one that could not connect). A response with `Connection: close` ends the connection with no retry needed: nothing more is sent on it. A 408 with nothing asked (a server timing an idle connection out) closes the connection the same way, and one that crosses a request is not its answer: the server never had the request (RFC 9110 §15.5.9), so it is sent again on a new connection, whatever its method. A 408 to the request sent again counts as its answer.
- **What fails a window:** sessions dropped, no responses, a session whose request went unanswered the whole window, a response with an unexpected status (`-s`), connect or read errors, and with `--ramp-p99`, p99 over it. A failing window is measured again straight away (no settle), up to `--ramp-tries` windows in all (2 by default), and the run stops after a step none of whose windows passed. The results are the passing window of the last step that passed, or the last window if none did; the exit code is 1 if none did.
- **`--addr-span`** gives each new connection the next address in turn, per thread. **`--seed`** makes each thread's arrivals and sessions the same on every run with the same `-t`. `ulimit -n` has to cover `-c`, and as with `--idle`, keep the connections open to each address under about 14K with `--addr-span`. Every session ends with its own close, which leaves its port in `TIME_WAIT` for a minute: at 5,720 sessions a second that is about 343K sockets, past the kernel's limit (`net.ipv4.tcp_max_tw_buckets`, often 262,144), which then logs an overflow and closes the rest without one. Harmless, and over loopback Linux reuses `TIME_WAIT` ports for new connections (`net.ipv4.tcp_tw_reuse`, 2 by default).

The step table prints as the run goes (on stderr with `--json`), a line per window: the step's rate, the sessions open as the window closed, req/s and latency over every request, each template's p99 when there are several, and reconnects, retries, drops and errors when there are any. Here against `tests/ramp_server.py --service-ms 1`, which answers one request at a time, 1 ms each, `--raw page.raw,search.raw -c 4096 -t 2 -d 5s --settle 5s --session-rate 50,100,200 --session-requests 1-4:60,10:40 --session-think 5ms:50,50ms:50 --session-mix 80,20 --ramp-p99 50ms`:

```
  Sessions:  50, 100, 200 new a second, each step 5s to settle, then a 5s window
             requests 1-4:60,10:40; think 5ms:50,50ms:50; mix 80,20
             a window fails on p99 over 50.00ms, as on drops, errors and silent sessions

  Step      Rate      Open      Req/s       p50       p90       p99     p99.9  p99 by template
     1        50         9        294    1.19ms    2.99ms    5.12ms    7.02ms  5.12ms/4.62ms
     2       100        15        547    2.40ms    5.72ms    8.83ms   10.10ms  8.83ms/8.62ms
     3       200       813        765  729.50ms  911.00ms  958.10ms  965.50ms  954.40ms/962.10ms   p99 over 50.00ms, measuring again
     3       200     1.13K        762     1.17s     1.29s     1.31s     1.31s  1.31s/1.31s   p99 over 50.00ms
  ...
  Sessions:   passed up to 100 new a second (step 2, p99 8.83ms); at 200, p99 over 50.00ms
```

stderr marks each step's start and each window's edges, `gcannon: step 3 begins, 200 sessions/s`, `gcannon: step 3 window open, 200 sessions/s` and `gcannon: step 3 window closed` (a window measured again has a pair of its own, with the same step), for a harness that reads the server's own counters (CPU, memory) over exactly the windows. Every 5 s it adds a line of the timeline, what the interval brought:

```
gcannon: 25.0s, step 3: 434 open, 1.06K arrived, 639 done, 759 req/s, p50 254.60ms, p99 501.10ms
```

`--json` describes the results' window at the top level and adds a `sessions` block: the plan, every window measured and the timeline. From a two-step run (`--session-rate 50,100 --settle 1s -d 2s -c 1024`, the same templates and draws):

```json
  "sessions": {
    "rates": [50, 100], "settle_sec": 1, "window_sec": 2,
    "requests": [{"lo": 1, "hi": 4, "weight": 60}, {"lo": 10, "hi": 10, "weight": 40}],
    "think": [{"mean_us": 5000, "weight": 50}, {"mean_us": 50000, "weight": 50}],
    "mix": [80, 20], "max_open": 1024, "p99_max_us": 50000,
    "stopped": "end", "max_rate": 100, "best": 1,
    "steps": [
      ...
      {"step": 2, "rate": 100, "retry": false, "elapsed_sec": 2.001, "arrivals": 206, "dropped": 0, "completed": 212, "failed": 0, "open": 18, "silent": 0, "requests": 1163, "responses": 1168, "rps": 583.82, "latency_us": {"p50": 2738, "p90": 9501, "p99": 16700, "p999": 18900, "samples": 1168}, "connect_us": {"p50": 12, "p99": 82, "samples": 206}, "per_template": [{"responses": 873, "latency_us": {"p50": 2855, "p99": 16700, "p999": 19400}}, {"responses": 295, "latency_us": {"p50": 2337, "p99": 16700, "p999": 18400}}], "reconnects": 0, "retried": 0, "errors": {"connect": 0, "read": 0}, "status": {"2xx": 1168, "3xx": 0, "4xx": 0, "5xx": 0, "other": 0}, "pass": true, "fail": null}
    ],
    "timeline": [
      {"t": 5.001, "step": 2, "open": 13, "arrivals": 345, "completed": 332, "rps": 393.72, "p50_us": 2115, "p99_us": 15800},
      ...
    ]
  }
```

`stopped` is `end` when every step ran, else the failing step's reason (`p99`, `dropped`, `errors`, `status`, `responses` or `silent`), or `interrupted` after Ctrl-C. `max_rate` is the rate of the last step that passed (0 if none) and `best` the index in `steps` of the window the results describe (-1 if none passed). `p99_max_us` is `null` without `--ramp-p99`. `open` is the sessions open as the window closed and `silent` those whose request went unanswered all window; `completed` and `failed` count the sessions that ended in the window, `connect_us` the sessions that connected in it.

`--session-rate` can't be combined with `--rate`, `-r`, `-p` above 1, `--ws`, `--idle`, `--ramp-up`, `--ramp`, `--ramp-step`, `--skew` and its options, `--tui`, `--connect-limit` or `--warmup-max`.

### HTTPS

`https://` targets run over TLS 1.3. OpenSSL does the handshake, then the record keys go to kernel TLS (kTLS), which encrypts and decrypts on the socket itself. The io_uring hot path is the same as for `http://`, and every mode works over TLS: pipelining, `--raw`, placeholders, `-r` and `--ws`.

```bash
gcannon https://localhost:8443/ -c 512 -t 8 -d 10s -p 16
gcannon https://localhost:8443/ws --ws -c 256 -t 8 -d 5s
```

- TLS 1.3 only, with the suites kernel TLS supports: AES-128-GCM (offered first), AES-256-GCM and ChaCha20-Poly1305.
- The server certificate is **not verified**. SNI is the URL's host name, and isn't sent for an IP address.
- Session tickets are ignored, so with `-r` every connection does a full handshake.
- Needs kernel TLS; gcannon checks for it at startup.
- Handshake failures count as connect errors. Failures after the handshake count as read errors: a record that doesn't decrypt, a fatal alert, or a server KeyUpdate (rekeying isn't supported). The first TLS failure's reason is printed to stderr.
- Bandwidth counts decrypted bytes.

## Output

### Default

```
gcannon — io_uring HTTP load generator
  Target:    localhost:8080/json
  Threads:   8
  Conns:     512 (64/thread)
  Pipeline:  16
  Duration:  5s

  Thread Stats   Avg      p50      p90      p99    p99.9
    Latency   1.82ms   1.70ms   2.50ms   4.90ms   7.10ms

  4823901 requests in 5.00s, 4823901 responses
  Throughput: 964.78K req/s
  Bandwidth:  72.36MB/s
  Status codes: 2xx=4823901, 3xx=0, 4xx=0, 5xx=0
  Reconnects: 0
```

### TUI Mode (`--tui`)

Enables a rich terminal interface with live progress and colored results.

**During execution** — progress bar, live throughput sparkline, and real-time stats:

```
  ████████████████████████████░░░░░░░░░░░░  70%   7s / 10s
  1.23M req/s  │  8.65M responses  │  456.78MB/s
  Req/s ▂▅▇█████▇▆▇████▇▆▅▆▇█              peak 1.45M
```

**Results** — colored tables with latency percentiles, throughput, status codes, and an adaptive latency histogram:

```
  Glass Cannon ── Results
  ──────────────────────────────────────────────────────────

  Latency

    ┌──────────┬──────────┬──────────┬──────────┬──────────┐
    │   Avg    │   p50    │   p90    │   p99    │  p99.9   │
    ├──────────┼──────────┼──────────┼──────────┼──────────┤
    │  1.82ms  │  1.70ms  │  2.50ms  │  4.90ms  │  7.10ms  │
    └──────────┴──────────┴──────────┴──────────┴──────────┘

  Throughput

    ┌──────────────┬──────────────────────────────────────┐
    │    Req/s     │ 964.78K                              │
    ├──────────────┼──────────────────────────────────────┤
    │  Bandwidth   │ 72.36MB/s                            │
    ├──────────────┼──────────────────────────────────────┤
    │    Total     │ 4.82M req / 4.82M resp in 5.00s     │
    └──────────────┴──────────────────────────────────────┘

  Status Codes

    ┌─────────────┬─────────────┬─────────────┬─────────────┐
    │     2xx     │     3xx     │     4xx     │     5xx     │
    ├─────────────┼─────────────┼─────────────┼─────────────┤
    │     4823901 │           0 │           0 │           0 │
    └─────────────┴─────────────┴─────────────┴─────────────┘

  Latency Distribution

    ≤  1.17ms  ██                                  2.45%
    ≤  1.34ms  ██████████████                     18.32%
    ≤  1.51ms  ██████████████████████████████     38.21%
    ≤  1.68ms  ████████████████████               24.56%
    ≤  1.85ms  ████████                            9.87%
    ≤  2.02ms  ████                                4.12%
    ≤  2.19ms  █                                   1.34%
    >  2.19ms  ▏                                   1.13%
```

The histogram adapts to your data — bucket boundaries are computed from the actual latency range, not fixed thresholds. Control granularity with `-b`:

```bash
gcannon http://localhost:8080/ --tui -b 30   # 30 buckets for more detail
gcannon http://localhost:8080/ --tui -b 5    # 5 buckets for a compact view
```

**Run history** — in TUI mode, bar graphs show req/s and avg latency across the last 10 runs (up to 100 stored in `~/.gcannon/history.bin`). The Y-axis adapts to the data range so small differences are visible. Each bar shows its value at the tip:

```
  Run History (5 runs)

    Req/s
              │                         3.51M
      3.52M │                         █████
            │               3.50M     █████
      3.49M │     3.48M     █████     █████
            │     █████     █████     █████
            │     █████     █████     █████
      3.46M └────────────────────────────────

    Avg Latency
            │ 152us
      154us │ █████
            │ █████                   148us
      149us │ █████     147us         █████
            │ █████     █████         █████
            │ █████     █████         █████
      144us └────────────────────────────────
```

Clear history with `gcannon --clear-history`.

Results are saved after every run (not just TUI mode) so the next `--tui` run always has history.

### Per-Template Latency

When using multiple raw request files, `--per-tpl-latency` tracks latency histograms per template:

```bash
gcannon http://localhost:8080 --raw get.raw,post.raw --per-tpl-latency -c 256 -t 4 -d 5s
```

Each template gets its own percentile breakdown (avg, p50, p90, p99, p99.9). Only allocated when the flag is passed — zero overhead otherwise.

### JSON Mode (`--json`)

Machine-readable output for scripts, CI pipelines, and dashboards. Prints a single JSON object to stdout with no banner or progress output.

```bash
gcannon http://localhost:8080/ -c 512 -t 8 -d 10s --json
```

```json
{
  "target": "localhost:8080/",
  "mode": "http",
  "connections": 512,
  "threads": 8,
  "pipeline_depth": 1,
  "duration_sec": 10,
  "elapsed_sec": 10.001,
  "requests": 9647800,
  "responses": 9647800,
  "rps": 964702.93,
  "bandwidth_bps": 72352719.50,
  "bytes_read": 723548160,
  "latency_us": {
    "avg": 530,
    "p50": 490,
    "p90": 820,
    "p99": 1950,
    "p999": 4100,
    "samples": 9647780
  },
  "status": { "2xx": 9647800, "3xx": 0, "4xx": 0, "5xx": 0, "other": 0 },
  "errors": { "connect": 0, "read": 0, "timeout": 0 },
  "reconnects": 0
}
```

In WebSocket mode, additional `ws_upgrades` and `ws_frames` fields are included. `--rate` adds a `rate` block, `--idle` an `idle` block, `--ramp-up` and `--idle` a `timeline`, `--ramp-p99` a `ramp` block (see [Ramp to a p99 threshold](#ramp-to-a-p99-threshold---ramp-p99)), `--skew` a `skew` block (see [Uneven load](#uneven-load-over-the-servers-cpus---skew)), with a `cost` block in it for `--skew-cost` (see [Uneven cost](#uneven-cost-over-the-servers-cpus---skew-cost)), and `--session-rate` a `sessions` block (see [Sessions](#sessions---session-rate)). Pipe to `jq` for filtering:

```bash
gcannon http://localhost:8080/ -c 512 -t 8 -d 5s --json | jq '.rps'
```

## How It Works

Each worker thread runs an independent io_uring event loop with zero cross-thread communication.

- **io_uring** with `SINGLE_ISSUER` + `DEFER_TASKRUN` for minimal kernel transitions
- **Provided buffer rings** for efficient recv (kernel picks buffers from a pre-registered pool)
- **Multishot recv** (one SQE arms continuous receive per connection)
- **Batch CQE processing** (up to 2048 completions per loop iteration)
- **Pre-built request buffers** (no per-request formatting)
- **Generation counters** in io_uring user-data to detect stale CQEs after reconnection
- **Kernel TLS** for `https://`: OpenSSL handles only the handshake, then the kernel encrypts and decrypts, so sends and receives stay plain io_uring ops on plaintext (receives use multishot recvmsg to see TLS record types)

```
main thread
  spawn N workers (warmup: >= 100ms and until every connection is set up;
                   reset stats, run for duration)
  --ramp-p99: per step, open the step's connections, warm up, reset stats,
              run for duration, have each worker copy its stats out, merge
              them and check p99; repeat until a step fails or -c
  --ramp-up, --idle: at each interval have the workers copy their stats out
              and zero them, and print a line; the workers open the rest of
              the connections over the ramp
  --session-rate: per step, set the rate sessions arrive at; every 5 s and at
              each window's edges have the workers copy their stats out and
              zero them; a window is the copies inside it
  join, aggregate stats, print

worker thread
  io_uring ring + provided buffer ring
  for each connection: connect -> send(pipeline) -> recv -> count -> refill -> [reconnect]
  --session-rate (session_loop): sessions arrive -> connect -> send -> recv -> think
              -> send ... -> close after the last response
  at the end: shutdown(SHUT_RD) wakes every pending recv, reap, close its connections
```

The source, by what it does:

| File | Holds |
|---|---|
| `src/main.c` | `main()`: parse, check, set up, run the mode, report |
| `src/options.c` | every setting in one struct; parsing, usage, the refusals |
| `src/templates.c` | `--raw` and `--raw-dir` files, placeholders, pipelines |
| `src/run.c` | the threads, signals, warmup and waits, the plain window, the report |
| `src/ramp.c`, `src/sessions.c`, `src/skew.c`, `src/timeline.c` | each mode's runner and output: `--ramp-p99`, `--session-rate`, `--skew`, `--idle` / `--ramp-up` |
| `src/report.c` | the results' text and JSON |
| `src/stats.c` | histograms, percentiles, merging |
| `src/worker.c` | the io_uring engine and `worker_loop` |
| `src/worker_session.c`, `src/worker_skew.c` | the workers' side of `--session-rate` and `--skew` |
| `src/http.c`, `src/ws.c`, `src/ktls.c` | HTTP/1.1 parsing, WebSocket frames, kernel TLS |
| `src/tui.c`, `src/history.c` | `--tui`, and the run history it compares with |

## Building

```bash
make          # build
make clean    # clean
```

Requires Linux 6.1+ (for io_uring features), `liburing-dev` and `libssl-dev` (OpenSSL 3).

HTTP parsing uses [picohttpparser](https://github.com/h2o/picohttpparser) (vendored in `external/`).
