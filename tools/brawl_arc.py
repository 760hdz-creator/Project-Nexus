"""Brawl .pac (ARC) reader: optional LZ77 (type 0x10 or 0x11) wrapper, then 'ARC\\0' with 0x20-byte entry
headers (type u16, index u16, size u32, ...) and data padded to 0x20.

python -I tools/brawl_arc.py <file.pac> [index out_path]   lists entries / extracts one."""
import struct
import sys


def lz10(b):
    assert b[0] == 0x10
    size = b[1] | (b[2] << 8) | (b[3] << 16)
    i = 4
    if size == 0:
        size = struct.unpack_from("<I", b, 4)[0]
        i = 8
    out = bytearray()
    while len(out) < size:
        flags = b[i]
        i += 1
        for bit in range(8):
            if len(out) >= size:
                break
            if flags & (0x80 >> bit):
                v = (b[i] << 8) | b[i + 1]
                i += 2
                n, d = (v >> 12) + 3, (v & 0xFFF) + 1
                for _ in range(n):
                    out.append(out[-d])
            else:
                out.append(b[i])
                i += 1
    return bytes(out)


def lz11(b):
    assert b[0] == 0x11
    size = b[1] | (b[2] << 8) | (b[3] << 16)
    i = 4
    if size == 0:
        size = struct.unpack_from("<I", b, 4)[0]
        i = 8
    out = bytearray()
    while len(out) < size:
        flags = b[i]
        i += 1
        for bit in range(8):
            if len(out) >= size:
                break
            if flags & (0x80 >> bit):
                t = b[i] >> 4
                if t == 0:
                    n = (((b[i] & 0xF) << 4) | (b[i + 1] >> 4)) + 0x11
                    d = (((b[i + 1] & 0xF) << 8) | b[i + 2]) + 1
                    i += 3
                elif t == 1:
                    n = (((b[i] & 0xF) << 12) | (b[i + 1] << 4) | (b[i + 2] >> 4)) + 0x111
                    d = (((b[i + 2] & 0xF) << 8) | b[i + 3]) + 1
                    i += 4
                else:
                    n = t + 1
                    d = (((b[i] & 0xF) << 8) | b[i + 1]) + 1
                    i += 2
                for _ in range(n):
                    out.append(out[-d])
            else:
                out.append(b[i])
                i += 1
    return bytes(out)


def entries(data):
    if data[0] == 0x10:
        data = lz10(data)
    elif data[0] == 0x11:
        data = lz11(data)
    assert data[:4] == b"ARC\0", data[:4]
    count = struct.unpack_from(">H", data, 6)[0]
    o, out = 0x40, []
    for _ in range(count):
        typ, idx, size = struct.unpack_from(">HHI", data, o)
        out.append((typ, idx, data[o + 0x20:o + 0x20 + size]))
        o += 0x20 + ((size + 0x1F) & ~0x1F)
    return out


if __name__ == "__main__":
    es = entries(open(sys.argv[1], "rb").read())
    if len(sys.argv) > 3:
        open(sys.argv[3], "wb").write(es[int(sys.argv[2])][2])
    else:
        for n, (typ, idx, d) in enumerate(es):
            print(n, typ, idx, len(d), d[:8].hex())
