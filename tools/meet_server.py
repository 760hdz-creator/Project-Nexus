#!/usr/bin/env python3
"""Meeting point for direct play (runtime/netrelay/direct.inl): tells a host and a joiner each other's address.

Usage: python3 meet_server.py [--port 28130] [--bind 0.0.0.0]     (standard library only, one UDP port)

Most home routers drop a packet from an address they never sent to, so a joiner's first packet never reached the host.
The host reports here while its room is open; a joiner asks with the join code; both get the other's address and send
at the same time, which opens both routers. The game itself never passes through here.

Packets, all 40 bytes: "NXM1", type, 3 zero bytes, cookie (8), code (6: IPv4, port), local address (6), padding.
  to the server:   H host with an open room, J joiner
  from the server: C here is your cookie, send again | P (host) a joiner's address | R (joiner) the host's address |
                   N no such room
In P and R: the public address (6) and the local one (6, zeros unless both are behind the same public address).
The cookie proves that the sender's address is real, and an answer is never larger than the question, so nobody can
use this server to flood someone else. A host can only register a code that holds its own public address.
Nothing is stored on disk and no address is logged, only counts.
"""
import argparse
import hashlib
import hmac
import os
import socket
import struct
import time

SIZE = 40
MAGIC = b"NXM1"
ROOM_LIFE = 45      # seconds without a report from the host
MAX_ROOMS = 20000
MAX_PER_IP = 8
RATE = 40           # packets a second from one address


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=28130)
    ap.add_argument("--bind", default="0.0.0.0")
    args = ap.parse_args()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind((args.bind, args.port))
    s.settimeout(1.0)
    secret = os.urandom(32)
    rooms = {}      # code (6 bytes) -> (public address, local address, time)
    rate = {}       # ip -> packets this second
    second = 0
    swept = logged = time.monotonic()
    asked = met = 0
    print(f"meeting point on UDP {args.port}", flush=True)

    def cookie(addr, slot):
        return hmac.new(secret, f"{addr[0]}:{addr[1]}:{slot}".encode(), hashlib.sha256).digest()[:8]

    def pack(addr):
        return socket.inet_aton(addr[0]) + struct.pack(">H", addr[1])

    def send(to, kind, body=b""):
        try:
            s.sendto((MAGIC + kind + b"\0\0\0" + body).ljust(SIZE, b"\0"), to)
        except OSError:
            pass

    while True:
        now = time.monotonic()
        if now - swept >= 5:
            swept = now
            rooms = {k: r for k, r in rooms.items() if now - r[2] < ROOM_LIFE}
        if now - logged >= 3600:
            logged = now
            print(f"last hour: {asked} join packets, {met} answered; {len(rooms)} rooms open", flush=True)
            asked = met = 0
        try:
            data, addr = s.recvfrom(2048)
        except (socket.timeout, OSError):
            continue
        if len(data) != SIZE or data[:4] != MAGIC:
            continue
        now = time.monotonic()
        if int(now) != second:
            second, rate = int(now), {}
        rate[addr[0]] = rate.get(addr[0], 0) + 1
        if rate[addr[0]] > RATE:
            continue
        kind, given, code, local = data[4:5], data[8:16], data[16:22], data[22:28]
        slot = int(now) // 60
        if not (hmac.compare_digest(given, cookie(addr, slot)) or hmac.compare_digest(given, cookie(addr, slot - 1))):
            send(addr, b"C", cookie(addr, slot))
            continue
        if kind == b"H":
            if code[:4] != socket.inet_aton(addr[0]):
                continue
            mine = sum(1 for k in rooms if k[:4] == code[:4]) if code not in rooms else 0
            if code in rooms or (len(rooms) < MAX_ROOMS and mine < MAX_PER_IP):
                rooms[code] = (addr, local, now)
        elif kind == b"J":
            asked += 1
            room = rooms.get(code)
            if not room or now - room[2] >= ROOM_LIFE:
                send(addr, b"N")
                continue
            met += 1
            host, host_local, _ = room
            same = host[0] == addr[0]
            send(host, b"P", pack(addr) + (local if same else bytes(6)))
            send(addr, b"R", pack(host) + (host_local if same else bytes(6)))


if __name__ == "__main__":
    main()
