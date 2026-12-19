#!/usr/bin/env python3
"""Keep-alive HTTP/1.1 server for the --session-rate tests.

With --log FILE it appends a JSON line for every connection once it ends:
  n        the requests it carried
  paths    the request paths it saw (a session sends one template)
  end      how it ended: "eof" (the client closed it cleanly, a FIN), "reset"
           (the client reset it), or "server" (closed here)
  pending  bytes of a request still unanswered when it ended
  gaps     the milliseconds from each response going out to the next request
           coming in: a session's think times
  addr     the address it came in on (with --host 0.0.0.0, --addr-span's)
  seq      its place in the order connections were accepted

A request's body (Content-Length) is read before it is answered, except with
--answer-early.

--close-after K closes a connection after its K-th response. --close-mode
header (the default) says so in that response, with Connection: close;
silent closes it right after, without a word, the way a server's keep-alive
limit ends a connection between requests.
--idle-408 MS answers a connection that has sent nothing for MS with a 408
and Connection: close, and closes it, as some servers time out an idle one.
--answer-early MS answers a request as soon as its headers are in, without
reading its body, and resets the connection MS later, as a server that turns
an upload down early does.

Binds an ephemeral port on --host (default 127.0.0.1) and prints "PORT <n>".
"""

import argparse
import asyncio
import json
import re
import resource
import socket
import struct
import sys
import time

OK = b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\nok"
CLOSE = (b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n"
         b"Connection: close\r\n\r\nok")
T408 = (b"HTTP/1.1 408 Request Timeout\r\nContent-Length: 0\r\n"
        b"Connection: close\r\n\r\n")
LENGTH = re.compile(rb"\r\ncontent-length:\s*(\d+)", re.I)


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--log")
    ap.add_argument("--close-after", type=int, default=0)
    ap.add_argument("--close-mode", choices=("header", "silent"), default="header")
    ap.add_argument("--idle-408", type=float, default=0.0)
    ap.add_argument("--answer-early", type=float, default=0.0)
    args = ap.parse_args()

    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))

    log = open(args.log, "a", buffering=1) if args.log else None
    accepted = [0]

    async def handle(reader, writer):
        seq = accepted[0]
        accepted[0] += 1
        n, paths, end, pending, gaps, last_out = 0, set(), "eof", 0, [], None
        try:
            while True:
                try:
                    read = reader.readuntil(b"\r\n\r\n")
                    head = await (asyncio.wait_for(read, args.idle_408 / 1000.0)
                                  if args.idle_408 > 0 else read)
                except asyncio.TimeoutError:
                    writer.write(T408)
                    end = "server"
                    break
                except asyncio.IncompleteReadError as e:
                    pending = len(e.partial)
                    break
                if last_out is not None:
                    gaps.append(round((time.monotonic() - last_out) * 1000.0, 3))
                n += 1
                paths.add(head.split(b" ", 2)[1].decode("latin-1"))
                if args.answer_early > 0:
                    writer.write(OK)
                    await writer.drain()
                    await asyncio.sleep(args.answer_early / 1000.0)
                    writer.get_extra_info("socket").setsockopt(
                        socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                    writer.transport.abort()
                    end = "server"
                    break
                m = LENGTH.search(head)
                if m:
                    await reader.readexactly(int(m.group(1)))
                last = args.close_after and n >= args.close_after
                writer.write(CLOSE if last and args.close_mode == "header" else OK)
                last_out = time.monotonic()
                if last:
                    end = "server"
                    break
        except (ConnectionResetError, BrokenPipeError):
            end = "reset"
        except asyncio.LimitOverrunError:
            end = "garbage"
        finally:
            if log:
                log.write(json.dumps({"n": n, "paths": sorted(paths), "end": end,
                                      "pending": pending, "gaps": gaps,
                                      "addr": writer.get_extra_info("sockname")[0],
                                      "seq": seq}) + "\n")
            writer.close()

    # --answer-early: no reading ahead into a body it is to leave unread, so
    # the kernel's buffers stay small and the client's upload stays in flight
    srv = await asyncio.start_server(handle, args.host, 0, backlog=4096,
                                     limit=1024 if args.answer_early > 0 else 2 ** 16)
    print("PORT %d" % srv.sockets[0].getsockname()[1], flush=True)
    async with srv:
        await srv.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        sys.exit(0)
