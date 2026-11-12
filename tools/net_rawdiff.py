"""Diff two raw set dumps written on a netplay DESYNC (session.cpp, PM_NET_DUMP=<prefix> -> <prefix>.<frame>.raw).
Usage: python -I tools/net_rawdiff.py host.raw join.raw [log with PM_RB_HEAPS=1 lines]
Prints each differing word (big-endian guest value on both sides) with the named heap that holds it."""
import struct
import sys


def load(path):
    data = open(path, "rb").read()
    pages = {}
    for at in range(0, len(data) - 4099, 4100):
        guest = struct.unpack_from("<I", data, at)[0]
        pages[guest] = data[at + 4:at + 4100]
    return pages


def heaps(path):
    out = []
    for line in open(path, encoding="utf-8", errors="replace"):
        parts = line.split()
        if line.startswith("[rb] heap ") and len(parts) >= 4 and "-" in parts[3]:
            lo, hi = parts[3].split("-")
            out.append((int(lo, 16), int(hi, 16), parts[2]))
    return out


def main():
    a, b = load(sys.argv[1]), load(sys.argv[2])
    hs = heaps(sys.argv[3]) if len(sys.argv) > 3 else []
    shown = 0
    for guest in sorted(set(a) & set(b)):
        pa, pb = a[guest], b[guest]
        if pa == pb:
            continue
        for ofs in range(0, 4096, 4):
            if pa[ofs:ofs + 4] != pb[ofs:ofs + 4]:
                addr = guest + ofs
                names = sorted({n for lo, hi, n in hs if lo <= addr < hi})
                print("%08X %08X %08X %s" % (addr, struct.unpack_from(">I", pa, ofs)[0],
                                              struct.unpack_from(">I", pb, ofs)[0], ",".join(names)))
                shown += 1
    print("%d words differ; pages only on one side: %d / %d" % (shown, len(set(a) - set(b)), len(set(b) - set(a))))


main()
