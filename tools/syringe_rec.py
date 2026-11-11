"""Syringe hooks for the static recompile: diff a MEM1 dump (runtime PM_RAMDUMP=<path>) against the
pre-linked image and print each branch Syringe wrote into code as a splice record.

sy_core hooks a site by writing `b tramp` over it; the trampoline (heap) holds the original
instruction, saves registers, `bl hook`, restores them and ends in `b site+4`. That is a Gecko C2
in shape, so prelink --gecko splices it the same way (record line "S <site> <tramp> <words...>").
Replace hooks: "S <site> <tramp> <b replacement>" plus the original-function stub the plugin calls
through a pointer, "O <stub> <first insn> <b site+4>" (prelink makes it a function).

Other changed code words (REX: BrawlEx bx_fighter repoints table loads and patches loops in DOL
and resident-module code when it loads) with --writes <gecko record>: "W <addr> 4 <value>" lines,
applied to the image like Gecko writes. Skipped: addresses the Gecko record covers (its runtime-only
writes stay runtime-only), low memory, and REX's data slot inside DOL code (ASLHelper 800B9E9C).

python -I tools/syringe_rec.py assets/pplus.elf <mem1.bin> [--writes <gecko record> [--merge <old record>]] > <record.txt>"""
import struct
import sys

MEM1, MEM1_SIZE = 0x80000000, 0x01800000
HOMES, HOMES_SIZE = 0x82000000, 0x02000000  # runtime memory.h; PM_RAMDUMP writes <path>.home


def elf_code(path, homes=False):
    d = open(path, "rb").read()
    shoff, = struct.unpack_from(">I", d, 0x20)
    shentsize, shnum = struct.unpack_from(">HH", d, 0x2E)
    out = []
    for i in range(shnum):
        _, typ, flags, addr, off, size = struct.unpack_from(">IIIIII", d, shoff + i * shentsize)
        if typ == 1 and flags & 4 and size and (MEM1 <= addr < MEM1 + MEM1_SIZE or homes and HOMES <= addr < HOMES + HOMES_SIZE):
            out.append((addr, d[off:off + size]))
    return out


def homes_hash(layout_path):
    """Hash of every module section home (prelink checks it: baked values point into homes)."""
    import json
    import zlib
    mods = json.load(open(layout_path))["modules"]
    key = sorted((m["name"], s["index"], s["home"]) for m in mods for s in m["sections"] if s["size"])
    return zlib.crc32(repr(key).encode())


def main():
    import os
    home_path = sys.argv[2] + ".home"
    home = open(home_path, "rb").read() if "--writes" in sys.argv and os.path.exists(home_path) else None
    code = elf_code(sys.argv[1], home is not None)
    ram = open(sys.argv[2], "rb").read()
    if home is not None:
        print("H %08X" % homes_hash(os.path.splitext(sys.argv[1])[0] + ".layout.json"))
    gecko_addrs = None
    if "--writes" in sys.argv:
        gecko_addrs = set()
        for line in open(sys.argv[sys.argv.index("--writes") + 1]):
            f = line.split()
            if f and f[0] in ("W", "C2"):
                gecko_addrs.add(int(f[1], 16) & ~3)
    writes = []

    def in_code(a):
        return any(b <= a < b + len(x) for b, x in code)

    def in_code_or_home(a):
        # module homes (plugins' text); a branch from the heap to a plugin home >32 MB away wrapped
        # (REX plugins at 0x83F0xxxx): prelink makes it absolute.
        if a < MEM1:
            a += 0x04000000
        return in_code(a) or HOMES <= a < HOMES + HOMES_SIZE

    def word(a):
        if home is not None and HOMES <= a < HOMES + HOMES_SIZE:
            return struct.unpack_from(">I", home, a - HOMES)[0]
        return struct.unpack_from(">I", ram, a - MEM1)[0]

    hooks = other = 0
    for base, data in code:
        for o in range(0, len(data) - 3, 4):
            site = base + o
            w = word(site)
            if w == struct.unpack_from(">I", data, o)[0]:
                continue
            d = w & 0x03FFFFFC
            d -= 0x04000000 if d & 0x02000000 else 0
            tramp = (site + d) & 0xFFFFFFFF
            if w >> 26 != 18 or w & 3 or in_code(tramp) or not MEM1 <= tramp < MEM1 + MEM1_SIZE:
                other += 1
                if gecko_addrs is not None and site >= 0x80004000 and site not in gecko_addrs                         and not 0x800B9E9C <= site < 0x800B9EA4:
                    writes.append((site, w))
                continue
            first = word(tramp)
            fd = first & 0x03FFFFFC
            fd -= 0x04000000 if fd & 0x02000000 else 0
            if first >> 26 == 18 and not first & 3 and in_code_or_home((tramp + fd) & 0xFFFFFFFF):
                # replace hook (syReplaceFunc): the trampoline is one `b replacement`, then a
                # pointer to the "original" stub [first insn, b site+4] the plugin may call.
                print("S %08X %08X %08X" % (site, tramp, first))
                hooks += 1
                stub = word(tramp + 4)
                if MEM1 <= stub < MEM1 + MEM1_SIZE and not in_code(stub):
                    w1 = word(stub + 4)
                    d1 = w1 & 0x03FFFFFC
                    d1 -= 0x04000000 if d1 & 0x02000000 else 0
                    if w1 >> 26 == 18 and not w1 & 3 and (stub + 4 + d1) & 0xFFFFFFFF == site + 4:
                        print("O %08X %08X %08X" % (stub, word(stub), w1))
                continue
            words = []
            for k in range(64):
                t = word(tramp + k * 4)
                words.append(t)
                td = t & 0x03FFFFFC
                td -= 0x04000000 if td & 0x02000000 else 0
                if t >> 26 == 18 and not t & 3 and (tramp + k * 4 + td) & 0xFFFFFFFF == site + 4:
                    break
            else:
                print(f"# {site:08X}: b {tramp:08X} without a branch back, skipped", file=sys.stderr)
                continue
            print("S %08X %08X %s" % (site, tramp, " ".join("%08X" % x for x in words)))
            hooks += 1
    # A rewritten `lis rX,hi; ... addi rX,rX,lo` feeding `lwzx; mtctr; bctr` repoints a jump table
    # (REX BrawlEx: sora_melee 80896E08 -> its own table in bx_fighter data, filled at run time): bake the
    # entries (while they stay near the bctr) so prelink can size the table and label the targets.
    # --merge <old record>: the old record wins where both have a word (a module relinked from disc
    # shows vanilla words again until its patcher runs: REX sora_melee at match load).
    old_w = []
    if "--merge" in sys.argv:
        old_w = [x.rstrip() for x in open(sys.argv[sys.argv.index("--merge") + 1]) if x.startswith("W ")]
        old_sites = {int(x.split()[1], 16) for x in old_w}
        writes = [(a, v) for a, v in writes if a not in old_sites]
    wmap = dict(writes)
    tables = 0
    for site, w in writes:
        if w >> 26 != 14:  # addi
            continue
        rx = (w >> 21) & 31
        if (w >> 16) & 31 != rx:
            continue
        hi = next((wmap[site - 4 * k] for k in range(1, 4) if site - 4 * k in wmap
                   and wmap[site - 4 * k] >> 26 == 15 and (wmap[site - 4 * k] >> 21) & 31 == rx), None)
        bctr = next((site + 4 * k for k in range(1, 6) if word(site + 4 * k) == 0x4E800420), None)
        if hi is None or bctr is None:
            continue
        lo = w & 0xFFFF
        tbase = ((hi & 0xFFFF) << 16) + (lo - 0x10000 if lo & 0x8000 else lo) & 0xFFFFFFFF
        if not (HOMES <= tbase < HOMES + HOMES_SIZE and home is not None or MEM1 <= tbase < MEM1 + MEM1_SIZE):
            continue
        n = 0
        while n < 0x400 and abs(word(tbase + 4 * n) - bctr) < 0x10000:
            print("W %08X 4 %08X" % (tbase + 4 * n, word(tbase + 4 * n)))
            n += 1
        print(f"# jump table {tbase:08X} for bctr {bctr:08X}: {n} entries", file=sys.stderr)
        tables += 1
    for site, w in writes:
        print("W %08X 4 %08X" % (site, w))
    # Writes already baked into this image no longer show in the diff: keep the old record's.
    for line in old_w:
        print(line)
    if old_w:
        print(f"syringe: {len(old_w)} W lines kept from the old record", file=sys.stderr)
    print(f"syringe: {hooks} hooks, {other} other changed code words ({len(writes)} written as W)", file=sys.stderr)


if __name__ == "__main__":
    main()
