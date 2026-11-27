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

Usage: python -I tools/prelink.py <Disc/DATA> <decomp config dir RSBE01_02> <out.elf> [--overlay <Project+ pf/module>]
"""
import os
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


def fnv1a(data):
    h = 0x811C9DC5
    for b in data:
        h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return h


def rel_hash(raw, rel):
    """FNV-1a 32 over every non-bss section's file bytes, then every import's relocation list
    (up to and including its R_DOLPHIN_END), in header order. The runtime OSLink HLE computes the
    same over the loaded (still unrelocated) buffer to pick the variant of a module ID."""
    parts = [raw[s["file_off"]:s["file_off"] + s["size"]] for s in rel["sections"] if s["size"] and s["file_off"]]
    for _, off in rel["imports"]:
        o = off
        while struct.unpack_from(">HBBI", raw, o)[1] != 203:
            o += 8
        parts.append(raw[off:o + 8])
    return fnv1a(b"".join(parts))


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


def module_data_splices(modules, splices):
    """Module code that jumps (plain b) into its own data: REX hides hook blocks in
    sora_menu_sel_char .data (8068EA54: b 806A2030 ... b 8068EA58). Handled like a Gecko C2
    splice: the block replaces the site word and runs to its first b/blr. A Gecko C2 at the same
    site wins (the codehandler patches after the module loads)."""
    have = {s for s, _, _ in splices}
    found = 0
    for rel in modules.values():
        secs = [s for s in rel["sections"] if s["size"] and not s["bss"]]
        data_secs = [s for s in secs if not s["exec"]]
        for s in secs:
            if not s["exec"]:
                continue
            d = s["data"]
            for o in range(0, len(d) - 3, 4):
                w = int.from_bytes(d[o:o + 4], "big")
                if w >> 26 != 18 or w & 3:
                    continue
                li = w & 0x3FFFFFC
                li -= (li & 0x2000000) << 1
                site = s["home"] + o
                t = (site + li) & 0xFFFFFFFF
                host = next((x for x in data_secs if x["home"] <= t < x["home"] + x["size"]), None)
                if host is None or site in have:
                    continue
                words = []
                for k in range((host["home"] + host["size"] - t) // 4):
                    q = int.from_bytes(host["data"][t - host["home"] + 4 * k:t - host["home"] + 4 * k + 4], "big")
                    words.append(q)
                    if (q >> 26 == 18 and not q & 1) or q == 0x4E800020 or k == 63:
                        break
                splices.append((site, t, words))
                have.add(site)
                found += 1
                print(f"module splice: {rel['name']} {site:08X} -> data {t:08X} ({len(words)} words)")
    return found


def module_self_patches(dol, modules):
    """REX/BrawlEx fighter modules patch code in their _prolog from a table in their own data:
    r6 = [T] (the module's fighter kind, static), entries from T+0x20 (16 bytes: dst, src, u16 esz,
    u16 count, u32 type): type 0xD8A copies `count` bytes src -> dst + esz*r6; a final 0x1D8A
    stores halfword r6 at +d of each of `count` addresses listed at src (d from the routine's sth;
    layout variants in the body). The routine is found by its
    `cmpwi r3,0xD8A` and the table by its `lis r8 / addi r8` (both relocated). Writes into the
    module's own sections are applied (the prolog repeats them at run time). Returns the aligned
    code words it changes in other modules / the DOL: [(address, new word)], the recompiler emits
    those per RAM (each EX fighter patches the shared sora_melee its own way)."""
    spans = [(s["addr"], s["data"], s.get("code", False)) for s in dol["sections"]]
    for r in modules.values():
        spans += [(s["home"], s["data"], s["exec"]) for s in r["sections"] if s["size"] and not s["bss"]]

    def find(a):
        for b, d, x in spans:
            if b <= a < b + len(d):
                return d, a - b, x
        return None, 0, False

    def rd(a, n=4):
        d, o, _ = find(a)
        return int.from_bytes(d[o:o + n], "big") if d is not None else None

    foreign = []  # (aligned address, new word); several per address (one per fighter module)
    patched_insns = set()  # instructions named by 0x1D8A lists (data pointers into .text, not entries)
    found = 0
    for rel in modules.values():
        own = [(s["home"], s["home"] + s["size"]) for s in rel["sections"] if s["size"] and not s["bss"]]
        for s in rel["sections"]:
            if not (s["size"] and s["exec"] and not s["bss"]):
                continue
            d = s["data"]
            for o in range(0, len(d) - 3, 4):
                if int.from_bytes(d[o:o + 4], "big") != 0x2C030D8A:  # cmpwi r3,0xD8A
                    continue
                hi = lo = None
                for k in range(o - 4, max(o - 0x80, -1), -4):
                    w = int.from_bytes(d[k:k + 4], "big")
                    if lo is None and w >> 16 == 0x3908:  # addi r8,r8,lo
                        lo = w & 0xFFFF
                    elif lo is not None and w >> 16 == 0x3D00:  # lis r8,hi
                        hi = w & 0xFFFF
                        break
                if hi is None:
                    continue
                t = ((hi << 16) + (lo - 0x10000 if lo & 0x8000 else lo)) & 0xFFFFFFFF
                kind = rd(t)
                if kind is None:
                    continue
                found += 1
                # Two routine layouts (words from the lis r8 to past the cmpwi r3,0x1D8A):
                # A (93+5 modules): r6 = [T]; 0xD8A dst += esz*r6 (mullw r5,r5,r6); one 0x1D8A entry.
                # B (10, e.g. ft_bayonetta): 0xD8A copies are not indexed; each 0x1D8A entry i
                #   stores r6 = [T + 4*i]. Both: lwz r4,0(r3); sth r6,d(r4) with d = 0 or 2.
                code = [int.from_bytes(d[j:j + 4], "big") for j in range(max(o - 0x80, 0), min(o + 0x80, len(d) - 3), 4)]
                indexed = 0x7CA531D6 in code  # mullw r5,r5,r6
                sth = [w for w in code if w >> 16 == 0xB0C4]  # sth r6,d(r4)
                disp = (sth[0] & 0xFFFF) if sth else 0
                writes = []  # (address, bytes)
                fmod = {}  # this module's foreign words
                e = t + 0x20
                n1d8a = 0
                while True:
                    typ = rd(e + 12)
                    if typ == 0xD8A:
                        dst, src, esz, cnt = rd(e), rd(e + 4), rd(e + 8, 2), rd(e + 10, 2)
                        sd, so, _ = find(src)
                        writes.append(((dst + (esz * kind if indexed else 0)) & 0xFFFFFFFF, bytes(sd[so:so + cnt])))
                        e += 16
                        continue
                    if typ == 0x1D8A:
                        lst, cnt = rd(e + 4), rd(e + 10, 2)
                        v = kind if indexed else rd(t + 4 * n1d8a)
                        for k in range(cnt):
                            writes.append((rd(lst + 4 * k) + disp, (v & 0xFFFF).to_bytes(2, "big")))
                            patched_insns.add(rd(lst + 4 * k) & ~3)
                        n1d8a += 1
                        e += 16
                        if indexed:
                            break
                        continue
                    break
                if os.environ.get("PM_SELFPATCH_LOG"):
                    halves = sorted({int.from_bytes(v, "big") for _, v in writes if len(v) == 2})
                    print(f"self-patch {rel['name']}: layout {'A' if indexed else 'B'} sth +{disp} kind {kind} "
                          f"{len(writes)} writes, 1D8A values {halves}")
                    print(f"self-patch {rel['name']} 1D8A at " + " ".join(f"{a_:08X}" for a_, v in writes if len(v) == 2))
                for a, data in writes:
                    for i, byte in enumerate(data):
                        x = a + i
                        dd, oo, is_exec = find(x)
                        if dd is None:
                            continue
                        if any(lo_ <= x < hi_ for lo_, hi_ in own):
                            dd[oo] = byte  # own code/data: as the prolog leaves it
                        elif is_exec:
                            w = x & ~3
                            cur = bytearray(fmod.get(w, rd(w)).to_bytes(4, "big"))
                            cur[x - w] = byte
                            fmod[w] = int.from_bytes(cur, "big")
                foreign += [(w, v) for w, v in fmod.items() if v != rd(w)]
    print(f"self-patch: {found} module patch tables, {len(foreign)} foreign code words")
    return sorted(set(foreign)), patched_insns


def same_sections(o, raw):
    """Indices of sections identical in o and raw (vanilla) when every vanilla code section is
    unchanged (same index, bytes, exec bit), else None."""
    a, b = parse_rel(o), parse_rel(raw)
    sa = {x["index"]: x for x in a["sections"] if x["size"]}
    same = set()
    for x in b["sections"]:
        if not x["size"]:
            continue
        y = sa.get(x["index"])
        ok = y is not None and y["size"] == x["size"] and y["exec"] == x["exec"] and (
            (x["file_off"] == 0 and y["file_off"] == 0) or
            (x["file_off"] and y["file_off"] and raw[x["file_off"]:x["file_off"] + x["size"]] == o[y["file_off"]:y["file_off"] + y["size"]]))
        if ok:
            same.add(x["index"])
        elif x["exec"]:
            # Code patched in place (REX sora_menu_sel_char: same .text size, ~1% of words changed):
            # the vanilla function bounds still hold.
            if y is None or y["size"] != x["size"] or not y["exec"] or not (x["file_off"] and y["file_off"]):
                return None
            va = raw[x["file_off"]:x["file_off"] + x["size"]]
            vb = o[y["file_off"]:y["file_off"] + y["size"]]
            changed = sum(va[i:i + 4] != vb[i:i + 4] for i in range(0, len(va), 4))
            if changed * 50 > len(va) // 4:
                return None
            same.add(x["index"])
    return same


def const_reg(ws, k, r, depth=0):
    """Constant value of GPR r just before instruction ws[k], from lis/addis/addi/ori/oris/mr above it in
    straight-line code (REX menu hook: lis r12; ...; ori r12,r12,lo; ori r7,r12,0x24; mtctr r7; bctrl).
    None when a branch, an unknown write to r or the 24-instruction window comes first."""
    j = k - 1
    while j >= 0 and k - j <= 24 and depth < 8:
        w = ws[j]
        op, rd, ra = w >> 26, (w >> 21) & 31, (w >> 16) & 31
        if op in (16, 18, 19):
            return None
        if op in (14, 15) and rd == r:  # addi / addis (lis when rA = 0)
            imm = w & 0xFFFF
            imm = (imm << 16) if op == 15 else imm - (0x10000 if imm & 0x8000 else 0)
            if ra == 0:
                return imm & 0xFFFFFFFF
            b = const_reg(ws, j, ra, depth + 1)
            return None if b is None else (b + imm) & 0xFFFFFFFF
        if op in (24, 25) and ra == r:  # ori / oris rA,rS
            b = const_reg(ws, j, rd, depth + 1)
            return None if b is None else b | ((w & 0xFFFF) << (16 if op == 25 else 0))
        if op == 31 and (w >> 1) & 0x3FF == 444 and ra == r and rd == (w >> 11) & 31:  # mr rA,rS
            return const_reg(ws, j, rd, depth + 1)
        if op in (10, 11, 36, 38, 44, 47, 48, 50, 52, 54):  # cmp, stores, FP loads without update: no GPR write
            j -= 1
            continue
        if op in (32, 34, 40, 42):  # GPR loads without update write rD only
            if rd == r:
                return None
            j -= 1
            continue
        if (op in (20, 21, 23, 24, 25, 26, 27, 28, 29, 30) and ra == r) or (op == 31 and r in (rd, ra))                 or (op not in (20, 21, 23, 24, 25, 26, 27, 28, 29, 30, 31) and r in (rd, ra)):
            return None  # written (or update-form address register): unknown
        j -= 1
    return None


def main():
    sys.path.insert(0, str(Path(__file__).parent))
    global relfuncs
    import relfuncs  # noqa: E402 (lazy: relfuncs imports this module)
    disc, cfg, out = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    dol = parse_dol((disc / "sys" / "main.dol").read_bytes())

    # --- load every REL, assign homes ---
    # Optional Project+ overlay (--overlay <pf/module>): a same-name REL replaces the vanilla module
    # (it becomes the ID's primary, which imports resolve to); other overlay RELs are extra variants
    # of an existing ID, picked at runtime by content hash. Overlay RELs have no symbols unless
    # byte-identical to vanilla: functions/switch tables come from tools/relfuncs.py.
    # --overlay may repeat; a later folder wins for the same file name (REX: pf/module, then the
    # modules REX ships inside common2.pac, e.g. its modified sora_melee).
    overlay_dirs = [Path(sys.argv[i + 1]) for i, a in enumerate(sys.argv) if a == "--overlay"]
    # name -> (section indices byte-identical to vanilla, vanilla raw): symbols only for those.
    partial_syms = {}
    overlay_files = {}
    for d in overlay_dirs:
        for p in d.glob("*.rel"):
            overlay_files[p.stem] = p
    overlay = bool(overlay_dirs)
    sources = []  # (name, raw, rel_dir with symbols or None, primary)
    vanilla_names = set()
    for rel_dir in sorted((cfg / "rels").iterdir(), key=lambda q: q.name.lower()):  # Windows order on every OS
        name = rel_dir.name
        vanilla_names.add(name)
        raw = (disc / "files" / "module" / f"{name}.rel").read_bytes()
        if name in overlay_files:
            o = overlay_files[name].read_bytes()
            if parse_rel(o)["id"] == parse_rel(raw)["id"]:
                same = same_sections(o, raw) if o != raw else None
                if same is not None:
                    partial_syms[name] = (same, raw)  # REX sora_melee: .text identical, data resized
                sources.append((name, o, rel_dir if o == raw or same is not None else None, True))
            else:  # same name, other ID (P+ st_config): variant of that ID, vanilla stays for its own
                sources.append((name, raw, rel_dir, True))
                sources.append((name + "@pplus", o, None, False))
        else:
            sources.append((name, raw, rel_dir, True))
    if overlay:
        # Extra RELs are variants of an existing ID; a brand-new ID (REX BrawlEx fighters such as
        # bx_fighter 128, ft_drluigi 137) gets its first file as the primary.
        known_ids = {parse_rel(raw)["id"] for _, raw, _, prim in sources if prim}
        for p in sorted(overlay_files.values(), key=lambda q: q.stem):
            if p.stem not in vanilla_names:
                raw = p.read_bytes()
                rid = parse_rel(raw)["id"]
                sources.append((p.stem, raw, None, rid not in known_ids))
                known_ids.add(rid)
    # --extra <dir>: RELs with module IDs of their own (Syringe sy_core.rel from P+ common2.pac,
    # pf/plugins), each the primary of its ID.
    # Syringe plugins share IDs (REX: AsyncRSP and Physics are both 202): the first of an ID is the
    # primary, later ones are variants picked by content hash like overlay RELs.
    if "--extra" in sys.argv:
        extra_ids = set()
        # Case-insensitive order on every OS: Windows Path sorting ignores case and the records (Syringe homes
        # hash) were taken there; plain sorting on Linux put REX Physics before lavaInjectLoader.
        for p in sorted(Path(sys.argv[sys.argv.index("--extra") + 1]).glob("*.rel"), key=lambda q: q.name.lower()):
            raw = p.read_bytes()
            rid = parse_rel(raw)["id"]
            sources.append((p.stem, raw, None, rid not in extra_ids))
            extra_ids.add(rid)

    # --fixed ID=HDR:BSS,... : modules that sit at a fixed heap address on console (Project+ OverlayCommon):
    # home = console address (header + section file offset, bss at the console bss address), so
    # Gecko codes and P+ asm constants that use console addresses hit the code that runs.
    fixed = {}
    if "--fixed" in sys.argv:
        for item in sys.argv[sys.argv.index("--fixed") + 1].split(","):
            mid_s, addrs = item.split("=")
            hdr_s, bss_s = addrs.split(":")
            fixed[int(mid_s)] = (int(hdr_s, 16), int(bss_s, 16))

    modules = {}  # name -> rel
    primary = {}  # module id -> name
    cursor = HOME_BASE
    for name, raw, rel_dir, is_primary in sources:
        rel = parse_rel(raw)
        present = [s for s in rel["sections"] if s["size"]]
        if rel_dir is not None and name in partial_syms:
            vpresent = [x for x in parse_rel(partial_syms[name][1])["sections"] if x["size"]]
            vsplit = dict(zip((x["index"] for x in vpresent), read_splits_sections(rel_dir / "splits.txt")))
            split_secs = [vsplit.get(x["index"]) if x["index"] in vsplit and (vsplit[x["index"]][1] == "code") == x["exec"]
                          else ((f".text{x['index']}" if x["exec"] else f".data{x['index']}"), "code" if x["exec"] else "data", SECTION_ALIGN)
                          for x in present]
        elif rel_dir is not None:
            split_secs = read_splits_sections(rel_dir / "splits.txt")
            if len(present) != len(split_secs):
                raise SystemExit(f"{name}: {len(present)} non-empty sections vs {len(split_secs)} in splits")
        else:
            split_secs = [(".text" if s["exec"] else f".data{s['index']}", "code" if s["exec"] else "data", SECTION_ALIGN) for s in present]
        fix = fixed.get(parse_rel(raw)["id"]) if is_primary else None
        for s, (sname, stype, salign) in zip(present, split_secs):
            if s["exec"] != (stype == "code"):
                raise SystemExit(f"{name}: section {s['index']} exec={s['exec']} but splits says {sname} {stype}")
            s["name"] = sname
            s["bss"] = s["file_off"] == 0
            s["data"] = None if s["bss"] else bytearray(raw[s["file_off"]:s["file_off"] + s["size"]])
            if fix:
                s["home"] = fix[1] if s["bss"] else fix[0] + s["file_off"]
                continue
            cursor = align_up(cursor, max(salign, SECTION_ALIGN))
            s["home"] = cursor
            cursor += s["size"]
        rel["fixed"] = bool(fix)
        cursor = align_up(cursor, 0x1000)
        rel["name"] = name
        rel["raw"] = raw
        rel["rel_dir"] = rel_dir
        rel["hash"] = rel_hash(raw, rel)
        if is_primary:
            if rel["id"] in primary:
                raise SystemExit(f"duplicate module id {rel['id']}")
            primary[rel["id"]] = name
        modules[name] = rel
    seen = {}
    for name, rel in list(modules.items()):
        if rel["id"] not in primary:
            raise SystemExit(f"{name}: module id {rel['id']} has no primary module")
        key = (rel["id"], rel["hash"])
        if key in seen:
            del modules[name]  # same sections + relocations under another file name: one copy serves both
            continue
        seen[key] = name
    def module_symbols(rel):
        # Decomp symbols of a module; for a partial match (overlay with unchanged code, resized
        # data) only those in sections byte-identical to vanilla.
        syms = read_symbols(rel["rel_dir"] / "symbols.txt")
        if rel["name"] not in partial_syms:
            return syms
        same = partial_syms[rel["name"]][0]
        idx = {x["name"]: x["index"] for x in rel["sections"] if x["size"]}
        return [x for x in syms if idx.get(x["section"]) in same]

    by_index = {name: {s["index"]: s for s in m["sections"] if s["size"]} for name, m in modules.items()}

    # --- apply relocations ---
    counts = {}
    rel24_targets = set()
    for mid, rel in modules.items():  # mid = module name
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
                if rtype == R_DOLPHIN_NOP or rtype == 0:  # 0 = R_PPC_NONE (REX ft_navarre has one)
                    continue
                if imp_mid == 0:
                    S = addend
                else:
                    target = mid if imp_mid == rel["id"] else primary.get(imp_mid)
                    if target is None:
                        raise SystemExit(f"{rel['name']} imports unknown module {imp_mid}")
                    if rsec not in by_index[target]:
                        raise SystemExit(f"{rel['name']} -> {modules[target]['name']} (id {imp_mid}): reloc type {rtype} into empty/missing section {rsec}, addend {addend:#x}")
                    S = by_index[target][rsec]["home"] + addend
                if sec["bss"]:
                    raise SystemExit(f"{rel['name']}: relocation into bss")
                apply_reloc(sec["data"], pos, rtype, sec["home"] + pos, S)
                if rtype == R_PPC_REL24:
                    rel24_targets.add(S)
                counts[rtype] = counts.get(rtype, 0) + 1

    gecko = apply_gecko(dol, modules) if "--gecko" in sys.argv else None
    if gecko is not None:
        module_data_splices(modules, gecko["splices"])
        sp_toggles, self_patched_insns = module_self_patches(dol, modules)
        gecko["toggles"] += sp_toggles

    # --- function list from decomp symbols ---
    funcs = {}
    for s in read_symbols(cfg / "symbols.txt"):
        if s["type"] == "function" and s["size"]:
            funcs[s["addr"]] = s["size"]
    discovered_jumps = set()
    for mid, rel in modules.items():
        if rel["rel_dir"] is None:
            # Symbol-less (Project+): discover. Only an ID's primary can be imported by others.
            others = [m["raw"] for n, m in modules.items() if n != mid] if primary[rel["id"]] == mid else []
            for ci, d in relfuncs.discover(rel["raw"], relfuncs.foreign_targets(rel["raw"], others)).items():
                base = by_index[mid][ci]["home"]
                for off, size in d["funcs"].items():
                    funcs[base + off] = size
                discovered_jumps |= {base + off for off in d["jump_targets"]}
            continue
        by_name = {s["name"]: s for s in rel["sections"] if s["size"]}
        for s in module_symbols(rel):
            if s["type"] == "function" and s["size"]:
                funcs[by_name[s["section"]]["home"] + s["addr"]] = s["size"]

    # 0x1D8A lists point at instructions (relocated ADDR32 into .text): discovery took them for
    # function entries and split there (ft_chief 82B83B74 cut `mr r31,r3 / li r4,kind` apart).
    if gecko:
        def word_at(a):
            for r in modules.values():
                for x in r["sections"]:
                    if x["size"] and x["exec"] and not x["bss"] and x["home"] <= a < x["home"] + len(x["data"]):
                        return u32(x["data"], a - x["home"])
            return None
        merged = 0
        for t in sorted(self_patched_insns):
            if t not in funcs:
                continue
            prev = [f for f in (t - 4 * k for k in range(1, 0x4000)) if f in funcs][:1]
            before = word_at(t - 4)  # a real entry follows a blr / b; a split mid-flow does not
            if prev and prev[0] + funcs[prev[0]] == t and before is not None and before != 0x4E800020 and before >> 26 != 18:
                funcs[prev[0]] += funcs.pop(t)
                merged += 1
        print(f"self-patch: merged {merged} functions split at patched immediates")

    import bisect
    if gecko:
        # C0 blocks are not recompiled yet: .gecko is data (beyond the function table's code range).
        for site in gecko["stubs"]:
            funcs[site] = 4
        fstarts = sorted(funcs)

        def func_of(a):
            i = bisect.bisect_right(fstarts, a) - 1
            return fstarts[i] if i >= 0 and fstarts[i] <= a < fstarts[i] + funcs[fstarts[i]] else None
        gecko_jumps = set()
        funcs.setdefault(0x800018A8, 4)  # codehandler: the runtime defines sub_800018A8 (Gecko engine)
        for t, size in gecko["c0"].items():
            funcs.setdefault(t, size)  # C0 "execute" blocks: the runtime engine calls them
        for t, size in gecko["embedded"].items():
            funcs.setdefault(t, size)
        print(f"gecko: {len(gecko['embedded'])} embedded asm snippets")
        for t, block_end in gecko["calls"].items():
            if block_end is not None:
                funcs.setdefault(t, block_end - t)  # code inside a block, called as a function
            elif func_of(t) not in (None, t):
                rel24_targets.add(t)  # mid-function (P+ code written into DOL text): split there
            elif t not in funcs and func_of(t) is None:
                nxt = min([f for f in fstarts if f > t] + [t + 0x1000])
                funcs[t] = nxt - t  # P+ code in a gap of DOL text (.init padding): up to the next function
                print(f"gecko: call target {t:08X} outside known code: function of 0x{nxt - t:X} bytes")
        for site, t in gecko["jumps"]:
            f = func_of(t)
            if f not in (None, t) and (site is None or func_of(site) != f):
                rel24_targets.add(t)  # b from a block into another function's body: split there
        for site, t, is_call in gecko["ctr_branches"]:
            block_end = next((e for s_, e in gecko["blocks"] if s_ <= t < e), None)
            if block_end is not None:
                funcs.setdefault(t, block_end - t)  # bctrl into code inside a block
                continue
            f = func_of(t)
            if f is None or f == t:
                continue
            if not is_call and func_of(site) == f:
                gecko_jumps.add(t)  # bctr back into the hooked function: a label
            else:
                rel24_targets.add(t)  # mid-function call / cross-function jump: split there (below)

    # --- --split <file>: entry points found at run time (PM_MISSING_FUNC "call to a guest address
    # with no function: ctr=X"), one hex address per line, '#' comments: split there ---
    if "--split" in sys.argv:
        for line in Path(sys.argv[sys.argv.index("--split") + 1]).read_text().splitlines():
            line = line.split("#")[0].strip()
            if line:
                rel24_targets.add(int(line, 16))

    # --- Modded images: constant `lis rX,hi; ori|addi rX,rX,lo; mtctr rX; bctr(l)` into the middle of a
    # game function = a hook jumping back (Syringe plugins, and mod fighter RELs: REX ft_joker 82E9F938 ->
    # 800E2090 in fn_800E1ED8 crashed a match). Every module is scanned: split there ---
    if gecko:
        import bisect as _bisect
        fstarts = sorted(funcs)
        for name in sorted(modules):
            for x in modules[name]["sections"]:
                if not (x["size"] and x["exec"] and not x["bss"]):
                    continue
                d = x["data"]
                ws = [u32(d, o) for o in range(0, len(d) - 3, 4)]
                for k in range(1, len(ws)):
                    if ws[k] not in (0x4E800420, 0x4E800421) or (ws[k - 1] & 0xFC1FFFFF) != 0x7C0903A6:
                        continue
                    t = const_reg(ws, k - 1, (ws[k - 1] >> 21) & 31)
                    if t is None:
                        continue
                    i = _bisect.bisect_right(fstarts, t) - 1
                    if i >= 0 and fstarts[i] < t < fstarts[i] + funcs[fstarts[i]]:
                        rel24_targets.add(t)
                        print(f"const bctr: {name} into {t:08X} (mid-function): split")

    import bisect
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
        if rel["rel_dir"] is None:
            continue
        by_name = {x["name"]: x for x in rel["sections"] if x["size"]}
        for s in module_symbols(rel):
            if s["name"].startswith("jumptable_"):
                tables.append((by_name[s["section"]]["home"] + s["addr"], s["size"]))

    # Tables the decomp names "@N": find `lis rA,H / addi rA,rA,L / lwzx rX,rA,rI / mtctr rX / bctr`.
    sym_size = {}
    for s in read_symbols(cfg / "symbols.txt"):
        sym_size.setdefault(s["addr"], s["size"])
    for mid, rel in modules.items():
        if rel["rel_dir"] is None:
            continue
        by_name = {x["name"]: x for x in rel["sections"] if x["size"]}
        for s in module_symbols(rel):
            if s["section"] in by_name:
                sym_size.setdefault(by_name[s["section"]]["home"] + s["addr"], s["size"])
    code_secs = [(sec["addr"], sec["data"]) for sec in dol["sections"] if sec["code"]]
    for rel in modules.values():
        if rel["rel_dir"] is None:
            continue  # switch tables of symbol-less modules come from relfuncs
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
            size = sym_size.get(tbase)
            if not size:
                # No symbol (table in a data section a mod resized, e.g. REX sora_melee): entries
                # run while they target the function that holds the bctr.
                site = sec_addr + off
                starts = sorted(funcs)
                i = bisect.bisect_right(starts, site) - 1
                if i < 0 or not starts[i] <= site < starts[i] + funcs[starts[i]]:
                    raise SystemExit(f"switch at {site:08X}: table {tbase:08X} has no sized symbol")
                f0, f1 = starts[i], starts[i] + funcs[starts[i]]
                n = 0
                while f0 <= (read_u32_at(tbase + n * 4) or 0) < f1:
                    n += 1
                if n == 0:
                    raise SystemExit(f"switch at {site:08X}: table {tbase:08X} has no sized symbol")
                size = n * 4
            tables.append((tbase, size))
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
    jump_targets |= discovered_jumps
    if gecko is not None:  # entries of jump tables BrawlEx swaps in (Syringe record data words)
        tog_targets = set()
        for a, v in gecko["toggles"]:  # branch targets of the patched versions need labels too
            if v >> 26 == 18 and not v & 3:
                d = v & 0x03FFFFFC
                tog_targets.add((a + d - (0x04000000 if d & 0x02000000 else 0)) & 0xFFFFFFFF)
            elif v >> 26 == 16 and not v & 3:
                d = v & 0xFFFC
                tog_targets.add((a + d - (0x10000 if d & 0x8000 else 0)) & 0xFFFFFFFF)
        for t in gecko["sy_targets"] | tog_targets:
            i = bisect.bisect_right(func_starts, t) - 1
            if i >= 0 and func_starts[i] <= t < func_starts[i] + funcs[func_starts[i]]:
                jump_targets.add(t)
    if gecko:
        jump_targets |= gecko_jumps
    # --- relocated b/bl into the middle of a function (Project+ code entering vanilla functions
    # past their prologue): split there; the recompiler emits a fall-through call ---
    if overlay:
        starts = sorted(funcs)
        for t in sorted(rel24_targets):
            i = bisect.bisect_right(starts, t) - 1
            if i >= 0 and starts[i] < t < starts[i] + funcs[starts[i]]:
                f = starts[i]
                end = f + funcs[f]
                funcs[f] = t - f
                funcs[t] = end - t
                starts.insert(i + 1, t)
        # Fixpoint: a non-link b/bc leaving its function must land on a function start.
        # DOL text too: a split there (Gecko/Syringe entry) leaves the head's branches into the tail.
        code = [(x["home"], x["data"]) for r in modules.values() for x in r["sections"] if x["size"] and x["exec"] and not x["bss"]]
        code += [(sec["addr"], sec["data"]) for sec in dol["sections"] if sec["code"]]
        while True:
            starts = sorted(funcs)
            added = set()
            for home, data in code:
                for off in range(0, len(data), 4):
                    w = u32(data, off)
                    op = w >> 26
                    if op == 18 and (w & 3) == 0:
                        d = w & 0x03FFFFFC
                        d -= 0x04000000 if d & 0x02000000 else 0
                    elif op == 16 and (w & 3) == 0:
                        d = w & 0xFFFC
                        d -= 0x10000 if d & 0x8000 else 0
                    else:
                        continue
                    a = home + off
                    t = FAR_BRANCHES.get(a, (a + d) & 0xFFFFFFFF)
                    i = bisect.bisect_right(starts, a) - 1
                    if i < 0 or not (starts[i] <= a < starts[i] + funcs[starts[i]]):
                        continue
                    if starts[i] <= t < starts[i] + funcs[starts[i]]:
                        continue
                    j = bisect.bisect_right(starts, t) - 1
                    if j >= 0 and starts[j] < t < starts[j] + funcs[starts[j]]:
                        added.add(t)
            if not added:
                break
            for t in sorted(added):
                st = sorted(funcs)
                j = bisect.bisect_right(st, t) - 1
                f = st[j]
                end = f + funcs[f]
                funcs[f] = t - f
                funcs[t] = end - t
            print(f"split {len(added)} functions at branch entry points")

    with open(out.with_suffix(".jumptargets.bin"), "wb") as f:
        for t in sorted(jump_targets):
            f.write(struct.pack(">I", t))

    # --- write ELF ---
    elf_secs = [(s["name"], s["addr"], s["data"], s["code"]) for s in dol["sections"]]
    by_home = sorted(modules.items(), key=lambda kv: (kv[1]["id"], kv[0] != primary[kv[1]["id"]], kv[0]))
    for mid, rel in by_home:
        for s in rel["sections"]:
            if s["size"] and not s["bss"]:
                # "fixed:" sections live in the game heap: the loader keeps them as pristine images only.
                elf_secs.append((f"{'fixed:' if rel.get('fixed') else ''}{rel['name']}{s['name']}", s["home"], s["data"], s["exec"]))
    if gecko:
        # Code lists at their RAM addresses for the recompiler; the game/engine loads them at run time
        # (RSBE01 sits in DOL .bss, which __start clears).
        elf_secs.append(("noload:.gecko", GECKO_GCT_BASE, gecko["gct"], False))
        elf_secs.append(("noload:.boost", GECKO_BOOST_BASE, gecko["boost"], False))
        for addr, data in sorted(gecko["code_writes"].items()):
            host = next((sd for sd in dol["sections"] if sd["addr"] <= addr < sd["addr"] + len(sd["data"])), None)
            if host is not None:  # inside a DOL data section: patch its bytes (no overlapping section)
                o = addr - host["addr"]
                host["data"][o:o + len(data)] = data[:len(host["data"]) - o]
            else:
                elf_secs.append((f"noload:.gecko_code_{addr:08X}", addr, bytearray(data), False))
        # Code range (function table) starts at the codehandler (0x800018A8, the runtime registers
        # the host Gecko engine there; spliced Syringe hooks bctrl to it) and covers custom functions
        # P+ builds below the DOL (0x80003FF0). "noload:" = not copied into RAM.
        lo = min([0x80001800] + [a & ~0x1F for a in gecko["stubs"]])
        elf_secs.insert(0, ("noload:.gecko_low", lo, bytearray(0x80004000 - lo), True))
        with open(out.with_suffix(".splices.bin"), "wb") as f:
            f.write(struct.pack(">I", len(gecko["splices"])))
            for site, blk, words in gecko["splices"]:
                f.write(struct.pack(">3I", site, blk, len(words)))
                f.write(b"".join(struct.pack(">I", w) for w in words))
    write_elf(out, elf_secs, dol["entry"])

    layout = {"home_base": HOME_BASE, "home_end": cursor, "dol_bss": list(dol["bss"]), "entry": dol["entry"], "modules": []}
    for mid, rel in by_home:
        def addr_of(sec_idx, off):
            return by_index[mid][sec_idx]["home"] + off if sec_idx else 0
        layout["modules"].append({
            "id": rel["id"], "name": rel["name"], "hash": rel["hash"], "primary": primary[rel["id"]] == mid,
            "sections": [{"index": s["index"], "name": s["name"], "home": s["home"], "size": s["size"],
                          "exec": s["exec"], "bss": s["bss"]} for s in rel["sections"] if s["size"]],
            "prolog": addr_of(rel["prolog_sec"], rel["prolog"]),
            "epilog": addr_of(rel["epilog_sec"], rel["epilog"]),
            "unresolved": addr_of(rel["unres_sec"], rel["unresolved"]),
        })
    out.with_suffix(".layout.json").write_text(json.dumps(layout, indent=1))
    # Syringe record "H <hash>": its baked values point into module homes (REX BrawlEx tables);
    # a home layout change makes them stale (re-take the record with this build).
    if "--syringe" in sys.argv:
        sys.path.insert(0, str(Path(__file__).parent))
        import syringe_rec
        for line in Path(sys.argv[sys.argv.index("--syringe") + 1]).read_text().splitlines():
            if line.startswith("H ") and int(line.split()[1], 16) != syringe_rec.homes_hash(out.with_suffix(".layout.json")):
                print("syringe: record was taken with other module homes: STALE, re-take it (PM_RAMDUMP + tools/syringe_rec.py)")
                sys.exit(2)
    # Binary layout for the runtime's OSLink HLE (big-endian u32s):
    #   count, then per module: id, hash, prolog, epilog, unresolved, nsec, nsec * (index, home, size, flags[1=exec,2=bss])
    #   hash = rel_hash(): non-bss section bytes + relocation lists (unrelocated); picks the variant of an ID.
    with open(out.with_suffix(".layout.bin"), "wb") as f:
        f.write(struct.pack(">I", len(layout["modules"])))
        for m in layout["modules"]:
            f.write(struct.pack(">6I", m["id"], m["hash"], m["prolog"], m["epilog"], m["unresolved"], len(m["sections"])))
            for sec in m["sections"]:
                flags = (1 if sec["exec"] else 0) | (2 if sec["bss"] else 0)
                f.write(struct.pack(">4I", sec["index"], sec["home"], sec["size"], flags))

    # Runtime-patched code words (site, patched word) the recompiler emits both ways.
    if gecko is not None:
        with open(out.with_suffix(".toggles.bin"), "wb") as f:
            for e in sorted(gecko["toggles"]):
                f.write(struct.pack(">2I", *e))
        print(f"toggles: {len(gecko['toggles'])} runtime-patched code words")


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


GECKO_GCT_BASE = 0x80566528   # RSBE01.GCT in guest RAM, console address (GCTRealMate.ini -b; gecko.cpp GCT_BASE)
GECKO_BOOST_BASE = 0x80550010  # BOOST.GCT (MultiGCT)


def apply_gecko(dol, modules):
    """--gecko <record.txt> <dir with RSBE01.GCT, BOOST.GCT>: code patches the runtime Gecko engine saw
    (PM_GECKO_RECORD) become part of the image: single-valued writes into code are applied to the
    bytes, C6 branches too, C2 inserts go to <out>.splices.bin for the recompiler to inline at the
    site. RSBE01.GCT becomes an image section at its runtime address so its C0 blocks can be
    recompiled as functions."""
    i = sys.argv.index("--gecko")
    rec_path, gct_dir = Path(sys.argv[i + 1]), Path(sys.argv[i + 2])
    import gct as gctmod
    rsbe = (gct_dir / "RSBE01.GCT").read_bytes()
    boost = (gct_dir / "BOOST.GCT").read_bytes()

    def gct_words(blk, n):
        for base, data in ((GECKO_GCT_BASE, rsbe), (GECKO_BOOST_BASE, boost)):
            if base <= blk and blk + n * 4 <= base + len(data):
                return [u32(data, blk - base + k * 4) for k in range(n)]
        raise SystemExit(f"gecko: block {blk:08X} not in a code list")

    # Code ranges: DOL text + fixed modules' exec sections (console addresses).
    code = [(s["addr"], s["data"]) for s in dol["sections"] if s["code"]]
    code += [(s["home"], s["data"]) for r in modules.values() if r.get("fixed") for s in r["sections"]
             if s["size"] and s["exec"] and not s["bss"]]

    # Module data: Syringe-record writes of jump tables a module fills at run time (REX BrawlEx).
    # Plus code at homes (REX BrawlEx patches fighter modules when they load).
    homes_data = [(s["home"], s["data"]) for r in modules.values() for s in r["sections"]
                  if s["size"] and not s["bss"] and (not s["exec"] or not r.get("fixed"))]

    def locate(a):
        for base, data in code + homes_data:
            if base <= a < base + len(data):
                return data, a - base
        return None, 0

    writes, c2, c6 = {}, {}, {}
    # Words other loaded code rewrote at run time (REX BrawlEx), from the Syringe record "W" lines.
    # Code: not baked; the recompiler emits both versions, picked by the word in RAM (BrawlEx patches
    # sora_melee on CSS entry and restores it for the match). Data (jump tables BrawlEx fills):
    # baked, entries become jump targets.
    sy_writes = []
    if "--syringe" in sys.argv:
        for x in Path(sys.argv[sys.argv.index("--syringe") + 1]).read_text().splitlines():
            if x.startswith("W "):
                f = x.split()
                sy_writes.append((int(f[1], 16), int(f[3], 16)))
    for line in rec_path.read_text().splitlines():
        f = line.split()
        if f[0] == "W":
            n = int(f[2])  # the codehandler aligns 16/32-bit writes (old records kept the raw address)
            writes.setdefault(int(f[1], 16) & ~(n - 1 if n in (2, 4) else 0), set()).add((n, int(f[3], 16)))
        elif f[0] == "C2":
            site, blk = int(f[1], 16), int(f[2], 16)
            if 0x83F00000 <= blk < 0x83F00000 + len(rsbe):  # recorded with the old host-chosen base
                blk += GECKO_GCT_BASE - 0x83F00000
            order = (0 if blk >= GECKO_GCT_BASE else 1, blk)  # run order: RSBE01, then BOOST (MultiGCT)
            if site not in c2 or order > c2[site][0]:
                c2[site] = (order, blk, int(f[3]))
        elif f[0] == "C6":
            c6[int(f[1], 16)] = int(f[2], 16)

    # Several values at one address from unconditional 04 writes only (outside any if): the engine
    # applies them in list order every run, so the last one stands (P+ 50CC nops 800E2188 after
    # the Code Menu wrote a bl there).
    last04, all04, cond04 = {}, {}, set()
    later = []  # unconditional 04/06 code writes: (order, address, bytes), order as c2's
    for name in ("RSBE01.GCT", "BOOST.GCT"):
        depth = 0
        lst, lbase = (0, GECKO_GCT_BASE) if name == "RSBE01.GCT" else (1, GECKO_BOOST_BASE)
        for ct, po, a, v, off, raw in gctmod.codes(gct_dir / name)[0]:
            if 0x20 <= ct <= 0x2E or 0xA0 <= ct <= 0xAE:
                if a & 1:
                    depth = max(0, depth - 1)
                depth += 1
            elif ct == 0xE2:
                depth = max(0, depth - (a & 0xFF))
            elif ct == 0xE0:
                depth = 0
            elif ct == 0x04 and not po:
                ad = 0x80000000 | (a & 0x01FFFFFC)  # the codehandler aligns 32-bit writes
                if depth:
                    cond04.add(ad)
                else:
                    last04[ad] = v
                    all04.setdefault(ad, set()).add(v)
                    later.append(((lst, lbase + off), ad, v.to_bytes(4, "big")))
            elif ct == 0x06 and not po and not depth:
                later.append(((lst, lbase + off), 0x80000000 | (a & 0x01FFFFFF), bytes(raw[8:8 + v])))
    # A C2 whose site word a later unconditional 04/06 overwrites is dead on console (the write
    # replaces the branch every run): no splice, the write's bytes go into the image (P+ ItemEx
    # supersedes Items.asm hooks at 806AB200/806AB234, BOOST CODE @ 800791F0 a CloneEngine hook).
    for site in sorted(c2):
        for order, ad, data in later:
            if ad < site + 4 and site < ad + len(data) and order > c2[site][0]:
                del c2[site]
                for k, b in enumerate(data):
                    dd, oo = locate(ad + k)
                    if dd is not None:
                        dd[oo] = b
                writes.pop(site, None)
                print(f"gecko: C2 at {site:08X} overwritten later by a write at {ad:08X}: not spliced")
                break
    for a, vals in writes.items():
        if len(vals) > 1 and a in last04 and a not in cond04 and all(n == 4 and v in all04[a] for n, v in vals):
            writes[a] = {(4, last04[a])}

    applied = dynamic = outside = 0
    patched_branches = []  # b/bl P+ wrote into game code
    for a, vals in sorted(writes.items()):
        if len(vals) != 1 or a in c2:
            dynamic += 1  # several values (Hooktype slots) or covered by a C2: stays a runtime write
            print(f"gecko: runtime-only write {a:08X} {sorted(vals)} c2={a in c2}")
            continue
        (n, v), = vals
        data, off = locate(a)
        if data is None:
            outside += 1
            continue
        data[off:off + n] = v.to_bytes(4, "big")[4 - n:]
        applied += 1
        if n == 4 and v >> 26 == 18 and not v & 2:
            patched_branches.append((a, v))
    for a, t in c6.items():
        data, off = locate(a)
        if data is not None:
            data[off:off + 4] = (0x48000000 | ((t - a) & 0x03FFFFFC)).to_bytes(4, "big")
    toggles, sy_targets = [], set()
    exec_ranges = [(b, b + len(d)) for b, d in code] + [
        (s["home"], s["home"] + s["size"]) for r in modules.values() if not r.get("fixed") for s in r["sections"]
        if s["size"] and s["exec"] and not s["bss"]]
    for a, v in sy_writes:
        data, off = locate(a)
        if data is None:
            outside += 1
        elif any(lo <= a < hi for lo, hi in exec_ranges):
            toggles.append((a, v))
        else:
            data[off:off + 4] = v.to_bytes(4, "big")
            sy_targets.add(v)

    # A C2 outside code makes a custom function at the site (P+ "HOOK @ $80003FF0" + `bla 0x3FF0`,
    # slots in DOL data/bss): it becomes a one-word function whose body is the spliced block.
    splices, stubs = [], []
    for site, (_, blk, lines) in sorted(c2.items()):
        if locate(site)[0] is None:
            stubs.append(site)
        splices.append((site, blk, gct_words(blk, lines * 2)))
    # --syringe <record>: Syringe hooks (tools/syringe_rec.py "S <site> <tramp> <words>"): the
    # trampoline is spliced like a C2 block (it ends in `b site+4`).
    if "--syringe" in sys.argv:
        for line in Path(sys.argv[sys.argv.index("--syringe") + 1]).read_text().splitlines():
            f = line.split()
            if f and f[0] == "S":
                site = int(f[1], 16)
                if site in c2:
                    raise SystemExit(f"syringe: {site:08X} also has a C2")
                tramp, words = int(f[2], 16), [int(x, 16) for x in f[3:]]
                # Syringe wrote `bl hook` for a plugin at its home (REX: 0x83F0xxxx), >32 MB from the
                # heap trampoline: the offset wrapped (target 0x7FFxxxxx). On console the plugin sits in
                # the heap nearby. Use the absolute form (bla 0x03Fxxxxx = 0x83Fxxxxx in splices).
                for k, w in enumerate(words):
                    if w >> 26 == 18 and not w & 2:
                        d = w & 0x03FFFFFC
                        d -= 0x04000000 if d & 0x02000000 else 0
                        t = (tramp + 4 * k + d) & 0xFFFFFFFF
                        if t < 0x80000000 and HOME_BASE <= t + 0x04000000 < 0x84000000:
                            words[k] = 0x48000002 | (w & 1) | ((t + 0x04000000) & 0x03FFFFFC)
                splices.append((site, tramp, words))
        splices.sort()

    # Constant indirect branches in the blocks: `lis rX,hi; ori|addi rX,rX,lo; mtctr rX; bctr(l)`.
    # P+ asm enters game code mid-function: bctrl calls (gfFileIO::readFile +0x208) need a function
    # start there; a bctr back into the hooked function is a jump (label via the jump-target list).
    ctr_branches = []  # (site, target, is_call)
    for site, _, words in splices:
        for k in range(len(words) - 3):
            w0, w1, w2, w3 = words[k:k + 4]
            x = (w0 >> 21) & 31
            if w0 >> 26 != 15 or (w0 >> 16) & 31 != 0:  # lis rX,hi
                continue
            if (w1 >> 26) not in (24, 14) or (w1 >> 21) & 31 != x or (w1 >> 16) & 31 != x:
                continue
            if w2 != (0x7C0903A6 | (x << 21)) or w3 not in (0x4E800420, 0x4E800421):
                continue
            lo = w1 & 0xFFFF
            if w1 >> 26 == 14 and lo & 0x8000:
                lo -= 0x10000
            t = (((w0 & 0xFFFF) << 16) + lo) & 0xFFFFFFFF if w1 >> 26 == 14 else ((w0 & 0xFFFF) << 16) | lo
            ctr_branches.append((site, t, w3 == 0x4E800421))
    # Relative bl from a block: GCTRealMate assembled the lists for their console addresses, so
    # targets are game functions, code P+ wrote into DOL text, or code inside another block.
    # Code P+ writes as data ("CODE @ $805A7A00" = 06 string write into bss): recompiled from the
    # written bytes when called (the engine puts the same bytes in RAM at run time).
    written = []  # (addr, bytes)
    for name in ("RSBE01.GCT", "BOOST.GCT"):
        for ct, po, a, v, off, raw in gctmod.codes(gct_dir / name)[0]:
            if ct == 0x06 and not po:
                written.append((0x80000000 | (a & 0x1FFFFFF), bytes(raw[8:8 + v])))
    blocks = [(blk, blk + len(words) * 4) for _, blk, words in splices]
    calls, code_writes = {}, {}  # call target -> end of the code holding it (None: game code)
    work = [(blk, words, site) for site, blk, words in splices]
    jumps = []  # (site or None, target): b out of a block / written code into game code
    # A b/bl written into game code that leaves the code ranges (custom code in bss): a call target.
    for a, v in patched_branches:
        d = v & 0x03FFFFFC
        d -= 0x04000000 if d & 0x02000000 else 0
        if v & 1 or locate((a + d) & 0xFFFFFFFF)[0] is None:
            work.append((a, [v | 1], None))
        else:
            jumps.append((a, (a + d) & 0xFFFFFFFF))  # b into another function's body: split (below)
    while work:
        blk, words, wsite = work.pop()
        for k, w in enumerate(words):
            if w >> 26 != 18 or w & 2:
                continue
            d = w & 0x03FFFFFC
            d -= 0x04000000 if d & 0x02000000 else 0
            t = (blk + k * 4 + d) & 0xFFFFFFFF
            if blk <= t < blk + len(words) * 4:
                continue
            if not w & 1:
                jumps.append((wsite, t))
                continue
            if t in calls:
                continue
            calls[t] = next((e for s_, e in blocks if s_ <= t < e), None)
            if calls[t] is None and locate(t)[0] is None:
                for addr, data in written:
                    if addr <= t < addr + len(data):
                        code_writes[addr] = data
                        calls[t] = addr + len(data)
                        blocks.append((addr, addr + len(data)))
                        work.append((addr, [u32(data, i) for i in range(0, len(data) - 3, 4)], None))
                        break
    # Asm snippets embedded in the lists as data (`46/4E` ba/po = next line + offset over a `66`
    # goto): P+ stores their address in tables and calls them indirectly. Code = words up to a blr.
    embedded = {}
    for name, gbase, gdata in (("RSBE01.GCT", GECKO_GCT_BASE, rsbe), ("BOOST.GCT", GECKO_BOOST_BASE, boost)):
        for ct, po, a, v, off, raw in gctmod.codes(gct_dir / name)[0]:
            if ct not in (0x46, 0x4E):
                continue
            rel = a & 0xFFFF
            rel -= 0x10000 if rel & 0x8000 else 0
            t = off + 8 + rel
            for k in range(t, min(t + 0x400, len(gdata) - 3), 4):
                w = u32(gdata, k)
                if w == 0x4E800020:
                    embedded[gbase + t] = k + 4 - t
                    break
                if w == 0 or w >> 26 in (0, 1, 5, 6, 9, 22, 56, 57, 58, 60, 61, 62):
                    break  # not code
    # Every "CODE @ $addr" (06 write) outside the code ranges that holds a blr: functions at its
    # start and after each blr (P+ packs several there and calls them through pointers too).
    for addr, data in written:
        if locate(addr)[0] is not None or len(data) < 8:
            continue
        words = [u32(data, i) for i in range(0, len(data) - 3, 4)]
        if 0x4E800020 not in words:
            continue
        start = 0
        for k, w in enumerate(words):
            if w == 0x4E800020:
                if start is not None:
                    embedded.setdefault(addr + start * 4, (k + 1 - start) * 4)
                start = k + 1 if k + 1 < len(words) and words[k + 1] != 0 else None
        code_writes.setdefault(addr, data)
    # Syringe original-function stubs ("O <stub> <insn> <b site+4>"): functions in the heap that
    # the replacement calls through a pointer; the hooked function is split after its first insn.
    if "--syringe" in sys.argv:
        for line in Path(sys.argv[sys.argv.index("--syringe") + 1]).read_text().splitlines():
            f = line.split()
            if f and f[0] == "O":
                stub, w0, w1 = int(f[1], 16), int(f[2], 16), int(f[3], 16)
                d = w1 & 0x03FFFFFC
                d -= 0x04000000 if d & 0x02000000 else 0
                code_writes[stub] = struct.pack(">II", w0, w1)
                embedded[stub] = 8
                jumps.append((None, (stub + 4 + d) & 0xFFFFFFFF))
    c0 = {}
    for name, lbase in (("RSBE01.GCT", GECKO_GCT_BASE), ("BOOST.GCT", GECKO_BOOST_BASE)):  # REX has BOOST C0s
        for ct, po, a, v, off, raw in gctmod.codes(gct_dir / name)[0]:
            if ct == 0xC0:
                c0[lbase + off + 8] = v * 8
    # Code-list addresses a 44 code stored as pointers (record "F": REX PSA command table at
    # 80543000, `.BA<-CmdNN` / `.BA->$80543000`), called through them: functions up to their blr.
    for line in rec_path.read_text().splitlines():
        f = line.split()
        if f and f[0] == "F":
            t = int(f[1], 16)
            n = 1
            while n < 0x400 and gct_words(t, n)[-1] != 0x4E800020:
                n += 1
            c0.setdefault(t, n * 4)
    # Hook blocks that store a constant into code at run time (REX CustomEnding: `lis r12,0x806C;
    # lis r3,0x4800; ori r3,r3,0x18; stw r3,0x1524(r12)` turns the ending's "movie done?" check into
    # `b 0x18` for a fighter without a movie, and restores the old word on the next entry). Those
    # words become toggles: the recompiler emits both versions, picked by the word in RAM. Only
    # straight-line constants: any branch or other write to a register forgets it.
    block_toggles = 0
    for _, _, words in splices:
        regs = {}
        for w in words:
            op, rs, ra, imm = w >> 26, (w >> 21) & 31, (w >> 16) & 31, w & 0xFFFF
            if op == 15 and ra == 0:  # lis rD,imm
                regs[rs] = (imm << 16) & 0xFFFFFFFF
            elif op == 24 and rs in regs:  # ori rA,rS,imm
                regs[ra] = regs[rs] | imm
            elif op == 36 and rs in regs and ra in regs:  # stw rS,d(rA)
                t = (regs[ra] + (imm - 0x10000 if imm & 0x8000 else imm)) & 0xFFFFFFFF
                data, off = locate(t)
                same = data is not None and int.from_bytes(data[off:off + 4], "big") == regs[rs]  # a restore
                if any(lo <= t < hi for lo, hi in exec_ranges) and not same and (t, regs[rs]) not in toggles:
                    toggles.append((t, regs[rs]))
                    block_toggles += 1
            elif op in (16, 18, 19):  # branches: other paths join here
                regs.clear()
            elif op != 36:
                regs.pop(rs, None)
                regs.pop(ra, None)
    print(f"gecko: {block_toggles} code words stored by hook blocks at run time (toggles)")
    print(f"gecko: {applied} code writes applied ({dynamic} runtime-only, {outside} outside code), "
          f"{len(c6)} C6, {len(splices)} C2 splices ({len(stubs)} custom functions), {len(c0)} C0 functions")
    return {"splices": splices, "c0": c0, "gct": bytearray(rsbe), "boost": bytearray(boost), "stubs": stubs,
            "ctr_branches": ctr_branches, "calls": calls, "code_writes": code_writes, "jumps": jumps,
            "toggles": toggles, "sy_targets": sy_targets,
            "blocks": blocks, "embedded": embedded}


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
