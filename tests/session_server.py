#!/usr/bin/env python3
"""Keep-alive HTTP/1.1 server for the --session-rate tests.

With --log FILE it appends a JSON line for every connection once it ends:
  n        the requests it carried
  paths    the request paths it saw (a session sends one template)
  end      how it ended: "eof" (the client closed it cleanly, a FIN), "reset"
           (the client reset it), or "server" (closed here, --close-after)
  pending  bytes of a request still unanswered when it ended
  gap_sum, gaps
           the time between each response going out and the next request
           coming in, summed, and how many: a session's think times
  addr     the address it came in on (with --host 0.0.0.0, --addr-span's)
  seq      its place in the order connections were accepted

--close-after K closes a connection after its K-th response. --close-mode
header (the default) says so in that response, with Connection: close;
silent closes it right after, without a word, the way a server's keep-alive
limit or idle timeout ends a connection between requests.
--service-ms S answers one request at a time, each after S ms (a slow server).

Binds an ephemeral port on --host (default 127.0.0.1) and prints "PORT <n>".
"""

import argparse
import asyncio
import json
import resource
import sys
import time

OK = b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\nok"
CLOSE = (b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n"
         b"Connection: close\r\n\r\nok")


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--log")
    ap.add_argument("--close-after", type=int, default=0)
    ap.add_argument("--close-mode", choices=("header", "silent"), default="header")
    ap.add_argument("--service-ms", type=float, default=0.0)
    args = ap.parse_args()

    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))

    log = open(args.log, "a", buffering=1) if args.log else None
    one_at_a_time = asyncio.Lock()
    accepted = [0]

    async def handle(reader, writer):
        seq = accepted[0]
        accepted[0] += 1
        n, paths, end, pending = 0, set(), "eof", 0
        gap_sum, gaps, last_out = 0.0, 0, None
        try:
            while True:
                try:
                    head = await reader.readuntil(b"\r\n\r\n")
                except asyncio.IncompleteReadError as e:
                    pending = len(e.partial)
                    break
                if last_out is not None:
                    gap_sum += time.monotonic() - last_out
                    gaps += 1
                n += 1
                paths.add(head.split(b" ", 2)[1].decode("latin-1"))
                if args.service_ms > 0:
                    async with one_at_a_time:
                        await asyncio.sleep(args.service_ms / 1000.0)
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
                                      "pending": pending, "gap_sum": gap_sum, "gaps": gaps,
                                      "addr": writer.get_extra_info("sockname")[0],
                                      "seq": seq}) + "\n")
            writer.close()

    srv = await asyncio.start_server(handle, args.host, 0, backlog=4096)
    print("PORT %d" % srv.sockets[0].getsockname()[1], flush=True)
    async with srv:
        await srv.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        sys.exit(0)
