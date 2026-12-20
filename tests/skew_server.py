#!/usr/bin/env python3
"""Keep-alive HTTP/1.1 server for the --skew tests, built the way a server with
one event loop per CPU is: one process per CPU, each pinned to its CPU with its
own SO_REUSEPORT listener on the same port. The kernel hands each connection to
one of them, and it stays there.

--procs N           processes, pinned to the first N CPUs this one may use
                    (fewer if it may use fewer)
--weights a,b,...   listeners each process opens on the port, in CPU order (1
                    each by default): the kernel hands connections to the
                    listeners evenly, so a process with 3 takes about 3 times
                    the connections of one with 1
--log FILE          append "<wall clock, ns> <path>" for every request, from
                    every process
--idle-timeout S    close a connection that has had no request for S seconds
--close-on-signal S once SIGUSR1 comes, close every connection at its first
                    answer S seconds later (a test sends it as gcannon's skewed
                    window opens, so the closes land inside the window)

GET /spin?us=N holds the process for N microseconds before it answers, the
way a CPU-heavy handler holds an event loop (--skew-cost's second request).

Binds an ephemeral port on 127.0.0.1 and prints "PORT <n> CPUS <a,b,...>" once
every process listens. SIGTERM stops them all.
"""

import argparse
import asyncio
import os
import resource
import signal
import socket
import sys
import time

OK = b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\nok"
SPIN = b"GET /spin?us="


def spin(head):
    """Busy-loop for the microseconds a /spin request names, if it is one."""
    if head.startswith(SPIN):
        digits = head[len(SPIN):].split(b" ", 1)[0]
        if digits.isdigit():
            end = time.perf_counter_ns() + int(digits) * 1000
            while time.perf_counter_ns() < end:
                pass


def listener(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    s.bind(("127.0.0.1", port))
    return s


async def serve(socks, idle_timeout, close_on_signal, log):
    close_at = [0.0]   # 0 until SIGUSR1
    if close_on_signal:
        asyncio.get_running_loop().add_signal_handler(
            signal.SIGUSR1, lambda: close_at.__setitem__(0, time.monotonic() + close_on_signal))

    async def handle(reader, writer):
        try:
            while True:
                if idle_timeout > 0:
                    head = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), idle_timeout)
                else:
                    head = await reader.readuntil(b"\r\n\r\n")
                if log is not None:
                    log.write(b"%d %s\n" % (time.time_ns(), head.split(b" ", 2)[1]))
                spin(head)
                writer.write(OK)
                if close_at[0] and time.monotonic() >= close_at[0]:
                    await writer.drain()
                    break
        except (asyncio.IncompleteReadError, asyncio.TimeoutError, ConnectionError,
                asyncio.LimitOverrunError):
            pass
        finally:
            writer.close()

    for sock in socks:
        await asyncio.start_server(handle, sock=sock, backlog=65535)
    await asyncio.Event().wait()


def child(cpu, port, listeners, idle_timeout, close_on_signal, log_path, ready):
    os.sched_setaffinity(0, {cpu})
    socks = [listener(port) for _ in range(listeners)]
    for sock in socks:
        sock.listen(65535)
    os.write(ready, b"1")
    os.close(ready)
    signal.signal(signal.SIGTERM, lambda *_: os._exit(0))
    signal.signal(signal.SIGUSR1, signal.SIG_IGN)   # serve takes it with --close-on-signal
    # O_APPEND and one write a line: the processes' lines never interleave
    log = open(log_path, "ab", buffering=0) if log_path else None
    asyncio.run(serve(socks, idle_timeout, close_on_signal, log))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--procs", type=int, default=4)
    ap.add_argument("--idle-timeout", type=float, default=0.0)
    ap.add_argument("--close-on-signal", type=float, default=0.0)
    ap.add_argument("--weights", default="")
    ap.add_argument("--log", default="")
    args = ap.parse_args()
    weights = [int(w) for w in args.weights.split(",")] if args.weights else []

    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))

    cpus = sorted(os.sched_getaffinity(0))[:max(1, args.procs)]
    # Holds the port; never listens, so it takes no connections
    hold = listener(0)
    port = hold.getsockname()[1]

    r, w = os.pipe()
    kids = []
    for k, cpu in enumerate(cpus):
        pid = os.fork()
        if pid == 0:
            os.close(r)
            child(cpu, port, weights[k] if k < len(weights) else 1,
                  args.idle_timeout, args.close_on_signal, args.log, w)
            os._exit(0)
        kids.append(pid)
    os.close(w)
    for _ in cpus:
        os.read(r, 1)

    def stop(*_):
        for pid in kids:
            try:
                os.kill(pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
        for pid in kids:
            try:
                os.waitpid(pid, 0)
            except ChildProcessError:
                pass
        sys.exit(0)

    def forward(*_):
        for pid in kids:
            try:
                os.kill(pid, signal.SIGUSR1)
            except ProcessLookupError:
                pass

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGUSR1, forward)
    print("PORT %d CPUS %s" % (port, ",".join(map(str, cpus))), flush=True)
    while True:
        signal.pause()


if __name__ == "__main__":
    main()
