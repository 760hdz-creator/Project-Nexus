"""Pre-link Brawl main.dol + every REL module into one big-endian ELF.

Each REL section gets a fixed "home" address (from HOME_BASE up), all REL
relocations are applied against those homes, and the result is written as an
ELF32 the recompiler loads. Also writes:
  - <out>.layout.json : per-module home addresses (runtime OSLink HLE uses it)
  - <out>.functions.toml : [main] functions = [...] from decomp symbols
  - <out>.branches.bin : (addr, target) BE u32 pairs for REL24 branches whose
    target is out of +-32MB from the home address; the instruction keeps its
    original displacement bits and the recompiler must use this table
  - <out>.jumptargets.bin : BE u32 list of every switch jump-table entry (bctr targets)

Usage: python -I tools/prelink.py <Disc/DATA> <decomp config dir RSBE01_02> <out.elf>
"""
import json
import re
import struct
import sys
from pathlib import Path

HOME_BASE = 0x82000000  # above MEM1 (0x80000000-0x81800000); runtime maps it
SECTION_ALIGN = 0x20
FAR_BRANCHES = {}  # home addr of b/bl -> absolute target (REL24 out of +-32MB)

R_PPC_NONE, R_PPC_ADDR32, R_PPC_ADDR24, R_PPC_ADDR16 = 0, 1, 2, 3
R_PPC_ADDR16_LO, R_PPC_ADDR16_HI, R_PPC_ADDR16_HA = 4, 5, 6
R_PPC_ADDR14, R_PPC_ADDR14_BRTAKEN, R_PPC_ADDR14_BRNTAKEN = 7, 8, 9
R_PPC_REL24, R_PPC_REL14, R_PPC_REL14_BRTAKEN, R_PPC_REL14_BRNTAKEN = 10, 11, 12, 13
R_DOLPHIN_NOP, R_DOLPHIN_SECTION, R_DOLPHIN_END = 201, 202, 203


def u32(b, o):
    return struct.unpack_from(">I", b, o)[0]


def parse_dol(data):
    secs = []
    for i in range(18):
        off = u32(data, 0x00 + i * 4)
        addr = u32(data, 0x48 + i * 4)
        size = u32(data, 0x90 + i * 4)
        if size:
            name = f"dol.text{i}" if i < 7 else f"dol.data{i - 7}"
            secs.append({"name": name, "addr": addr, "data": bytearray(data[off:off + size]), "code": i < 7})
    return {"sections": secs, "bss": (u32(data, 0xD8), u32(data, 0xDC)), "entry": u32(data, 0xE0)}


def parse_rel(data):
    h = struct.unpack_from(">12I4B3I", data, 0)
    rel = {
        "id": h[0], "num_sections": h[3], "sec_info": h[4], "version": h[7], "bss_size": h[8],
        "rel_off": h[9], "imp_off": h[10], "imp_size": h[11],
        "prolog_sec": h[12], "epilog_sec": h[13], "unres_sec": h[14], "bss_sec": h[15],
        "prolog": h[16], "epilog": h[17], "unresolved": h[18],
    }
    rel["align"] = u32(data, 0x40) if rel["version"] >= 2 else 0x20
    rel["bss_align"] = u32(data, 0x44) if rel["version"] >= 2 else 0x20
    sections = []
    for i in range(rel["num_sections"]):
        off, size = struct.unpack_from(">II", data, rel["sec_info"] + i * 8)
        sections.append({"index": i, "exec": bool(off & 1), "file_off": off & ~1, "size": size})
    rel["sections"] = sections
    imps = []
    for i in range(rel["imp_size"] // 8):
        mid, off = struct.unpack_from(">II", data, rel["imp_off"] + i * 8)
        imps.append((mid, off))
    rel["imports"] = imps
    return rel


def read_splits_sections(path):
    """Ordered section list from a dtk splits.txt 'Sections:' block: [(name, type, align)]."""
    out = []
    in_block = False
    for line in Path(path).read_text().splitlines():
        if line.startswith("Sections:"):
            in_block = True
            continue
        if in_block:
            if not line.strip():
                break
            m = re.match(r"\s+(\S+)\s+type:(\S+)\s+align:(\d+)", line)
            if m:
                out.append((m.group(1), m.group(2), int(m.group(3))))
    return out


SYM_RE = re.compile(r"^(\S+) = (\.\w+):0x([0-9A-Fa-f]+); // type:(\w+)(?: size:0x([0-9A-Fa-f]+))?")


def read_symbols(path):
    syms = []
    for line in Path(path).read_text().splitlines():
        m = SYM_RE.match(line)
        if m:
            syms.append({"name": m.group(1), "section": m.group(2), "addr": int(m.group(3), 16),
                         "type": m.group(4), "size": int(m.group(5), 16) if m.group(5) else 0})
    return syms


def align_up(x, a):
    return (x + a - 1) & ~(a - 1)


def apply_reloc(buf, off, rtype, P, S):
    """buf: section bytearray; off: offset in it; P: home addr of patched location; S: target."""
    if rtype == R_PPC_ADDR32:
        struct.pack_into(">I", buf, off, S & 0xFFFFFFFF)
    elif rtype == R_PPC_ADDR24:
        v = u32(buf, off)
        struct.pack_into(">I", buf, off, (v & ~0x03FFFFFC) | (S & 0x03FFFFFC))
    elif rtype in (R_PPC_ADDR16, R_PPC_ADDR16_LO):
        struct.pack_into(">H", buf, off, S & 0xFFFF)
    elif rtype == R_PPC_ADDR16_HI:
        struct.pack_into(">H", buf, off, (S >> 16) & 0xFFFF)
    elif rtype == R_PPC_ADDR16_HA:
        struct.pack_into(">H", buf, off, ((S >> 16) + (1 if S & 0x8000 else 0)) & 0xFFFF)
    elif rtype in (R_PPC_ADDR14, R_PPC_ADDR14_BRTAKEN, R_PPC_ADDR14_BRNTAKEN):
        v = u32(buf, off)
        struct.pack_into(">I", buf, off, (v & ~0xFFFC) | (S & 0xFFFC))
    elif rtype == R_PPC_REL24:
        d = (S - P) & 0xFFFFFFFF
        if not (d < 0x02000000 or d >= 0xFE000000):
            FAR_BRANCHES[P] = S  # recompiler reads target from side table
            return
        v = u32(buf, off)
        struct.pack_into(">I", buf, off, (v & ~0x03FFFFFC) | (d & 0x03FFFFFC))
    elif rtype in (R_PPC_REL14, R_PPC_REL14_BRTAKEN, R_PPC_REL14_BRNTAKEN):
        d = (S - P) & 0xFFFFFFFF
        v = u32(buf, off)
        struct.pack_into(">I", buf, off, (v & ~0xFFFC) | (d & 0xFFFC))
    elif rtype == R_PPC_NONE:
        pass
    else:
        raise ValueError(f"unhandled reloc type {rtype}")


def main():
    disc, cfg, out = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    dol = parse_dol((disc / "sys" / "main.dol").read_bytes())

    # --- load every REL, assign homes ---
    modules = {}
    cursor = HOME_BASE
    for rel_dir in sorted((cfg / "rels").iterdir()):
        name = rel_dir.name
        raw = (disc / "files" / "module" / f"{name}.rel").read_bytes()
        rel = parse_rel(raw)
        split_secs = read_splits_sections(rel_dir / "splits.txt")
        present = [s for s in rel["sections"] if s["size"]]
        if len(present) != len(split_secs):
            raise SystemExit(f"{name}: {len(present)} non-empty sections vs {len(split_secs)} in splits")
        for s, (sname, stype, salign) in zip(present, split_secs):
            if s["exec"] != (stype == "code"):
                raise SystemExit(f"{name}: section {s['index']} exec={s['exec']} but splits says {sname} {stype}")
            s["name"] = sname
            s["bss"] = s["file_off"] == 0
            cursor = align_up(cursor, max(salign, SECTION_ALIGN))
            s["home"] = cursor
            s["data"] = None if s["bss"] else bytearray(raw[s["file_off"]:s["file_off"] + s["size"]])
            cursor += s["size"]
        cursor = align_up(cursor, 0x1000)
        rel["name"] = name
        rel["raw"] = raw
        if rel["id"] in modules:
            raise SystemExit(f"duplicate module id {rel['id']}")
        modules[rel["id"]] = rel
    by_index = {mid: {s["index"]: s for s in m["sections"] if s["size"]} for mid, m in modules.items()}

    # --- apply relocations ---
    counts = {}
    for mid, rel in modules.items():
        raw = rel["raw"]
        for imp_mid, off in rel["imports"]:
            sec = None
            pos = 0
            o = off
            while True:
                roff, rtype, rsec, addend = struct.unpack_from(">HBBI", raw, o)
                o += 8
                if rtype == R_DOLPHIN_END:
                    break
                if rtype == R_DOLPHIN_SECTION:
                    sec = by_index[mid][rsec]
                    pos = 0
                    continue
                pos += roff
                if rtype == R_DOLPHIN_NOP:
                    continue
                if imp_mid == 0:
                    S = addend
                else:
                    if imp_mid not in modules:
                        raise SystemExit(f"{rel['name']} imports unknown module {imp_mid}")
                    S = by_index[imp_mid][rsec]["home"] + addend
                if sec["bss"]:
                    raise SystemExit(f"{rel['name']}: relocation into bss")
                apply_reloc(sec["data"], pos, rtype, sec["home"] + pos, S)
                counts[rtype] = counts.get(rtype, 0) + 1

    # --- function list from decomp symbols ---
    funcs = {}
    for s in read_symbols(cfg / "symbols.txt"):
        if s["type"] == "function" and s["size"]:
            funcs[s["addr"]] = s["size"]
    for mid, rel in modules.items():
        by_name = {s["name"]: s for s in rel["sections"] if s["size"]}
        for s in read_symbols(cfg / "rels" / rel["name"] / "symbols.txt"):
            if s["type"] == "function" and s["size"]:
                funcs[by_name[s["section"]]["home"] + s["addr"]] = s["size"]

    # --- MWCC register save/restore entry points (_savegpr_N etc. are labels inside one function) ---
    helper_re = re.compile(r"^_(save|rest)(gpr|fpr)_\d+$")
    func_starts = sorted(funcs)
    import bisect
    for s in read_symbols(cfg / "symbols.txt"):
        if s["type"] == "label" and helper_re.match(s["name"]):
            i = bisect.bisect_right(func_starts, s["addr"]) - 1
            start = func_starts[i]
            end = start + funcs[start]
            if not (start <= s["addr"] < end):
                raise SystemExit(f"{s['name']} not inside a function")
            funcs[s["addr"]] = end - s["addr"]

    # --- switch jump tables: every entry (already relocated) is a bctr target ---
    def read_u32_at(addr):
        for sec in dol["sections"]:
            if sec["addr"] <= addr < sec["addr"] + len(sec["data"]):
                return u32(sec["data"], addr - sec["addr"])
        for rel in modules.values():
            for sec in rel["sections"]:
                if sec["size"] and not sec["bss"] and sec["home"] <= addr < sec["home"] + sec["size"]:
                    return u32(sec["data"], addr - sec["home"])
        raise SystemExit(f"jump table address {addr:08X} not in any section")

    tables = []
    for s in read_symbols(cfg / "symbols.txt"):
        if s["name"].startswith("jumptable_"):
            tables.append((s["addr"], s["size"]))
    for mid, rel in modules.items():
        by_name = {x["name"]: x for x in rel["sections"] if x["size"]}
        for s in read_symbols(cfg / "rels" / rel["name"] / "symbols.txt"):
            if s["name"].startswith("jumptable_"):
                tables.append((by_name[s["section"]]["home"] + s["addr"], s["size"]))

    # Tables the decomp names "@N": find `lis rA,H / addi rA,rA,L / lwzx rX,rA,rI / mtctr rX / bctr`.
    sym_size = {}
    for s in read_symbols(cfg / "symbols.txt"):
        sym_size.setdefault(s["addr"], s["size"])
    for mid, rel in modules.items():
        by_name = {x["name"]: x for x in rel["sections"] if x["size"]}
        for s in read_symbols(cfg / "rels" / rel["name"] / "symbols.txt"):
            if s["section"] in by_name:
                sym_size.setdefault(by_name[s["section"]]["home"] + s["addr"], s["size"])
    code_secs = [(sec["addr"], sec["data"]) for sec in dol["sections"] if sec["code"]]
    for rel in modules.values():
        code_secs += [(x["home"], x["data"]) for x in rel["sections"] if x["size"] and x["exec"] and not x["bss"]]
    known = {a for a, _ in tables}
    for sec_addr, data in code_secs:
        for off in range(16, len(data) - 3, 4):
            if u32(data, off) != 0x4E800420:  # bctr
                continue
            mt, lw = u32(data, off - 4), u32(data, off - 8)
            if (mt & 0xFC1FFFFF) != 0x7C0903A6 or (lw & 0xFC0007FE) != 0x7C00002E:  # mtctr rX / lwzx
                continue
            rx, ra = (lw >> 21) & 31, (lw >> 16) & 31
            if ((mt >> 21) & 31) != rx:
                continue
            lo = hi = None
            rb = None
            for k in range(off - 12, max(off - 0x1000, -1), -4):
                w = u32(data, k)
                if lo is None:
                    if k < off - 48:
                        break
                    if (w >> 26) == 14 and ((w >> 21) & 31) == ra:  # addi rA,rB,L
                        lo = w & 0xFFFF
                        rb = (w >> 16) & 31
                elif (w >> 26) == 15 and ((w >> 21) & 31) == rb and ((w >> 16) & 31) == 0:  # lis rB,H
                    hi = w & 0xFFFF
                    break
            if lo is None or hi is None:
                continue
            tbase = ((hi << 16) + (lo - 0x10000 if lo & 0x8000 else lo)) & 0xFFFFFFFF
            if tbase in known:
                continue
            if not sym_size.get(tbase):
                raise SystemExit(f"switch at {sec_addr + off:08X}: table {tbase:08X} has no sized symbol")
            tables.append((tbase, sym_size[tbase]))
            known.add(tbase)

    jump_targets = set()
    func_starts = sorted(funcs)
    for addr, size in tables:
        for k in range(size // 4):
            t = read_u32_at(addr + k * 4)
            i = bisect.bisect_right(func_starts, t) - 1
            if i < 0 or not (func_starts[i] <= t < func_starts[i] + funcs[func_starts[i]]):
                raise SystemExit(f"jump table {addr:08X}[{k}] -> {t:08X} not inside a function")
            jump_targets.add(t)
    with open(out.with_suffix(".jumptargets.bin"), "wb") as f:
        for t in sorted(jump_targets):
            f.write(struct.pack(">I", t))

    # --- write ELF ---
    elf_secs = [(s["name"], s["addr"], s["data"], s["code"]) for s in dol["sections"]]
    for mid, rel in sorted(modules.items()):
        for s in rel["sections"]:
            if s["size"] and not s["bss"]:
                elf_secs.append((f"{rel['name']}{s['name']}", s["home"], s["data"], s["exec"]))
    write_elf(out, elf_secs, dol["entry"])

    layout = {"home_base": HOME_BASE, "home_end": cursor, "dol_bss": list(dol["bss"]), "entry": dol["entry"], "modules": []}
    for mid, rel in sorted(modules.items()):
        def addr_of(sec_idx, off):
            return by_index[mid][sec_idx]["home"] + off if sec_idx else 0
        layout["modules"].append({
            "id": mid, "name": rel["name"],
            "sections": [{"index": s["index"], "name": s["name"], "home": s["home"], "size": s["size"],
                          "exec": s["exec"], "bss": s["bss"]} for s in rel["sections"] if s["size"]],
            "prolog": addr_of(rel["prolog_sec"], rel["prolog"]),
            "epilog": addr_of(rel["epilog_sec"], rel["epilog"]),
            "unresolved": addr_of(rel["unres_sec"], rel["unresolved"]),
        })
    out.with_suffix(".layout.json").write_text(json.dumps(layout, indent=1))
    # Binary layout for the runtime's OSLink HLE (big-endian u32s):
    #   count, then per module: id, prolog, epilog, unresolved, nsec, nsec * (index, home, size, flags[1=exec,2=bss])
    with open(out.with_suffix(".layout.bin"), "wb") as f:
        f.write(struct.pack(">I", len(layout["modules"])))
        for m in layout["modules"]:
            f.write(struct.pack(">5I", m["id"], m["prolog"], m["epilog"], m["unresolved"], len(m["sections"])))
            for sec in m["sections"]:
                flags = (1 if sec["exec"] else 0) | (2 if sec["bss"] else 0)
                f.write(struct.pack(">4I", sec["index"], sec["home"], sec["size"], flags))

    with open(out.with_suffix(".functions.toml"), "w") as f:
        f.write("functions = [\n")
        for a in sorted(funcs):
            f.write(f"  {{ address = 0x{a:08X}, size = 0x{funcs[a]:X} }},\n")
        f.write("]\n")

    with open(out.with_suffix(".branches.bin"), "wb") as f:
        for a in sorted(FAR_BRANCHES):
            f.write(struct.pack(">II", a, FAR_BRANCHES[a]))

    print(f"jump_tables={len(tables)} jump_targets={len(jump_targets)} far_branches={len(FAR_BRANCHES)} modules={len(modules)} home=0x{HOME_BASE:08X}-0x{cursor:08X} functions={len(funcs)} "
          f"elf_sections={len(elf_secs)} relocs={dict(sorted(counts.items()))}")


def write_elf(path, secs, entry):
    shstr = bytearray(b"\0")
    names = []
    for name, *_ in secs:
        names.append(len(shstr))
        shstr += name.encode() + b"\0"
    names.append(len(shstr))
    shstr += b".shstrtab\0"

    ehsize, phsize, shsize = 52, 32, 40
    off = ehsize + phsize
    body = bytearray()
    offsets = []
    for _, _, data, _ in secs:
        pad = align_up(off + len(body), 0x20) - (off + len(body))
        body += b"\0" * pad
        offsets.append(off + len(body))
        body += data
    shstr_off = off + len(body)
    body += shstr
    shoff = align_up(off + len(body), 4)
    body += b"\0" * (shoff - off - len(body))

    lo = min(a for _, a, _, _ in secs)
    hi = max(a + len(d) for _, a, d, _ in secs)
    hdr = bytearray(b"\x7fELF\x01\x02\x01" + b"\0" * 9)
    hdr += struct.pack(">HHIIIIIHHHHHH", 2, 20, 1, entry, ehsize, shoff, 0, ehsize, phsize, 1, shsize,
                       len(secs) + 2, len(secs) + 1)
    ph = struct.pack(">IIIIIIII", 1, 0, lo, lo, 0, hi - lo, 7, 0x20)
    sh = bytearray(b"\0" * shsize)
    for i, (name, addr, data, code) in enumerate(secs):
        flags = 0x2 | (0x4 if code else 0x1)  # ALLOC | EXECINSTR or WRITE
        sh += struct.pack(">IIIIIIIIII", names[i], 1, flags, addr, offsets[i], len(data), 0, 0, 0x20, 0)
    sh += struct.pack(">IIIIIIIIII", names[-1], 3, 0, 0, shstr_off, len(shstr), 0, 0, 1, 0)
    Path(path).write_bytes(bytes(hdr) + ph + bytes(body) + bytes(sh))


if __name__ == "__main__":
    main()
