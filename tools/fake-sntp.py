#!/usr/bin/env python3
"""A tiny SNTP server for tests: it serves a made-up time, or deliberately broken replies.

    tools/fake-sntp.py --port 9310 --time "2026-12-18 03:59:50"

The served clock starts at --time (UTC) when the first request arrives and runs on from there,
so a test knows what the client will see however long the boot took. Without --time it serves
the real time of this computer. The ports --port+1 ... --port+5 answer in ways a client must
reject:
    +1  origin timestamp does not echo the request      +2  stratum 0 (kiss of death)
    +3  a time in 1999                                  +4  mode 1 instead of 4 (server)
    +5  leap indicator 3 (server not synchronized)
"""
import argparse, calendar, selectors, socket, struct, time

NTP_DELTA = 2208988800

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=9310)
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--time", help='UTC "YYYY-MM-DD HH:MM:SS" served to the first request')
    a = ap.parse_args()
    base = calendar.timegm(time.strptime(a.time, "%Y-%m-%d %H:%M:%S")) if a.time else None
    first = None
    sel = selectors.DefaultSelector()
    for kind in range(6):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind((a.bind, a.port + kind))
        sel.register(s, selectors.EVENT_READ, kind)
    while True:
        for key, _ in sel.select():
            data, peer = key.fileobj.recvfrom(512)
            if len(data) < 48:
                continue
            kind = key.data
            mono = time.monotonic()
            if base is None:
                now = time.time()
            else:
                if first is None:
                    first = mono
                now = base + (mono - first)
            if kind == 3:
                now = calendar.timegm((1999, 12, 31, 23, 59, 0))
            ts = struct.pack(">II", (int(now) + NTP_DELTA) & 0xFFFFFFFF, int((now % 1) * 2**32))
            li, mode, stratum = 0, 4, 2
            origin = data[40:48]
            if kind == 1: origin = bytes(8)
            if kind == 2: stratum = 0
            if kind == 4: mode = 1
            if kind == 5: li = 3
            reply = struct.pack(">BBbb", li << 6 | 4 << 3 | mode, stratum, 6, -20) + bytes(8) + b"FAKE" + ts + origin + ts + ts
            key.fileobj.sendto(reply, peer)
            print("port +%d: request from %s, served %s" % (kind, peer[0], time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(now))), flush=True)

if __name__ == "__main__":
    main()
