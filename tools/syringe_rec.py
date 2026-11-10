"""Syringe hooks for the static recompile: diff a MEM1 dump (runtime PM_RAMDUMP=<path>) against the
pre-linked image and print each branch Syringe wrote into code as a splice record.

sy_core hooks a site by writing `b tramp` over it; the trampoline (heap) holds the original
instruction, saves registers, `bl hook`, restores them and ends in `b site+4`. That is a Gecko C2
in shape, so prelink --gecko splices it the same way (record line "S <site> <tramp> <words...>").
Replace hooks: "S <site> <tramp> <b replacement>" plus the original-function stub the plugin calls
through a pointer, "O <stub> <first insn> <b site+4>" (prelink makes it a function).

python -I tools/syringe_rec.py assets/pplus.elf <mem1.bin> >> <record.txt>"""
import struct
import sys

MEM1, MEM1_SIZE = 0x80000000, 0x01800000


def elf_code(path):
    d = open(path, "rb").read()
    shoff, = struct.unpack_from(">I", d, 0x20)
    shentsize, shnum = struct.unpack_from(">HH", d, 0x2E)
    out = []
    for i in range(shnum):
        _, typ, flags, addr, off, size = struct.unpack_from(">IIIIII", d, shoff + i * shentsize)
        if typ == 1 and flags & 4 and MEM1 <= addr < MEM1 + MEM1_SIZE and size:
            out.append((addr, d[off:off + size]))
    return out


def main():
    code = elf_code(sys.argv[1])
    ram = open(sys.argv[2], "rb").read()

    def in_code(a):
        return any(b <= a < b + len(x) for b, x in code)

    def in_code_or_home(a):
        return in_code(a) or 0x82000000 <= a < 0x83000000  # module homes (plugins' text)

    def word(a):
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
    print(f"syringe: {hooks} hooks, {other} other changed code words", file=sys.stderr)


if __name__ == "__main__":
    main()
