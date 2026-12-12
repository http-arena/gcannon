#!/usr/bin/env python3
"""Keep-alive HTTP/1.1 server for the placeholder tests: answers every request
with 200 and records it in --log, one JSON line per request with the
connection's number (in the order connections were accepted), the request
line and the body. Binds an ephemeral port on 127.0.0.1 and prints
"PORT <n>" once it listens; SIGTERM stops it.
"""

import argparse
import json
import socket
import sys
import threading

OK = b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\nok"


def serve(conn, cid, log, lock):
    buf = b""
    try:
        while True:
            while b"\r\n\r\n" not in buf:
                data = conn.recv(65536)
                if not data:
                    return
                buf += data
            head, buf = buf.split(b"\r\n\r\n", 1)
            lines = head.split(b"\r\n")
            length = 0
            for h in lines[1:]:
                name, _, value = h.partition(b":")
                if name.strip().lower() == b"content-length":
                    length = int(value.strip())
            while len(buf) < length:
                data = conn.recv(65536)
                if not data:
                    return
                buf += data
            body, buf = buf[:length], buf[length:]
            with lock:
                log.write(json.dumps({"conn": cid, "line": lines[0].decode("latin-1"),
                                      "body": body.decode("latin-1")}) + "\n")
                log.flush()
            conn.sendall(OK)
    except OSError:
        pass
    finally:
        conn.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", required=True)
    args = ap.parse_args()

    log = open(args.log, "w", encoding="utf-8")
    lock = threading.Lock()
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(4096)
    print("PORT %d" % srv.getsockname()[1], flush=True)

    cid = 0
    while True:
        try:
            conn, _ = srv.accept()
        except OSError:
            sys.exit(0)
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        threading.Thread(target=serve, args=(conn, cid, log, lock), daemon=True).start()
        cid += 1


if __name__ == "__main__":
    main()
