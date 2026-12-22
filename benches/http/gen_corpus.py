#!/usr/bin/env python3
"""Generate deterministic length-prefixed HTTP/1.1 request corpus for parse+route."""
import struct
import sys

def main() -> None:
    out_path = sys.argv[1] if len(sys.argv) > 1 else "corpus.bin"
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 1000
    reqs: list[bytes] = []
    for i in range(count):
        m = i % 10
        if m in (0, 1, 2):
            r = (
                "GET /plaintext HTTP/1.1\r\n"
                "Host: localhost\r\n"
                "User-Agent: wrk/4.1.0\r\n"
                "Accept: */*\r\n"
                "\r\n"
            )
        elif m in (3, 4, 5):
            r = (
                "GET /json HTTP/1.1\r\n"
                "Host: localhost\r\n"
                "User-Agent: wrk/4.1.0\r\n"
                "Accept: application/json\r\n"
                "Connection: keep-alive\r\n"
                "\r\n"
            )
        elif m in (6, 7):
            uid = 1000 + i * 17
            pid = 50000 + i * 31
            r = (
                f"GET /users/{uid}/posts/{pid} HTTP/1.1\r\n"
                "Host: localhost\r\n"
                "User-Agent: bench/1.0\r\n"
                "Accept: */*\r\n"
                f"X-Request-Id: req-{i:06d}\r\n"
                "\r\n"
            )
        elif m == 8:
            r = (
                f"GET /missing/{i} HTTP/1.1\r\n"
                "Host: localhost\r\n"
                "User-Agent: bench/1.0\r\n"
                "\r\n"
            )
        else:
            r = (
                "POST /plaintext HTTP/1.1\r\n"
                "Host: localhost\r\n"
                "Content-Length: 0\r\n"
                "\r\n"
            )
        reqs.append(r.encode("ascii"))
    with open(out_path, "wb") as f:
        for r in reqs:
            f.write(struct.pack("<I", len(r)))
            f.write(r)

if __name__ == "__main__":
    main()