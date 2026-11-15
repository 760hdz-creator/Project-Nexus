"""Function and switch-table discovery for REL modules without symbols (Project+ RELs).

discover(raw) -> {section index: {"funcs": {off: size}, "jump_targets": set(off)}} (section-relative).

Function entries: prolog/epilog/unresolved, REL24 targets in the module's own code, plus code
addresses taken as data (ADDR32 / ADDR16_LO relocs) that are not switch-table entries. A function
ends where the next one starts. Switch tables: found from `lis/addi/lwzx/mtctr/bctr` sequences
whose lis/addi carry ADDR16_HA/LO relocs to a data section; entries = the run of ADDR32 relocs to
code from the table base.

Validate: python -I tools/relfuncs.py <Disc/DATA> <decomp config dir RSBE01_02>
  compares discovery with decomp symbols for every vanilla REL.
"""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from prelink import parse_rel, read_symbols, read_splits_sections, u32  # noqa: E402

R_ADDR32, R_ADDR16_LO, R_ADDR16_HA, R_REL24, R_REL14 = 1, 4, 6, 10, 11
R_NOP, R_SECTION, R_END = 201, 202, 203


def self_relocs(raw, rel):
    """(src_sec, src_off, type, dst_sec, dst_off) for relocations against the module itself."""
    out = []
    for mid, off in rel["imports"]:
        if mid != rel["id"]:
            continue
        sec = pos = None
        o = off
        while True:
            roff, rtype, rsec, addend = struct.unpack_from(">HBBI", raw, o)
            o += 8
            if rtype == R_END:
                break
            if rtype == R_SECTION:
                sec, pos = rsec, 0
                continue
            pos += roff
            if rtype != R_NOP:
                out.append((sec, pos, rtype, rsec, addend))
    return out


def foreign_targets(raw_self, others):
    """{sec: set(off)}: code offsets in this module referenced by relocations of other modules."""
    me = parse_rel(raw_self)["id"]
    out = {}
    for raw in others:
        rel = parse_rel(raw)
        if rel["id"] == me:
            continue  # another variant of this ID: its "imports" of the ID are self-relocations
        for mid, off in rel["imports"]:
            if mid != me:
                continue
            o = off
            while True:
                roff, rtype, rsec, addend = struct.unpack_from(">HBBI", raw, o)
                o += 8
                if rtype == R_END:
                    break
                if rtype in (R_REL24, R_ADDR32, R_ADDR16_LO):
                    out.setdefault(rsec, set()).add(addend)
    return out


def discover(raw, extra=None, heuristics=True):
    rel = parse_rel(raw)
    secs = {s["index"]: s for s in rel["sections"] if s["size"]}
    code = {i for i, s in secs.items() if s["exec"]}
    relocs = self_relocs(raw, rel)
    at = {(s, o): (t, ds, do) for s, o, t, ds, do in relocs}

    # Switch tables: lis rB,ha / addi rA,rB,lo / ... lwzx / mtctr / bctr; lis/addi relocated to data.
    table_slots = set()
    tables = []  # (code sec, bctr off, data sec, table off)
    for ci in code:
        s = secs[ci]
        data = raw[s["file_off"]:s["file_off"] + s["size"]]
        for off in range(8, len(data) - 3, 4):
            if u32(data, off) != 0x4E800420:
                continue
            mt, lw = u32(data, off - 4), u32(data, off - 8)
            if (mt & 0xFC1FFFFF) != 0x7C0903A6 or (lw & 0xFC0007FE) != 0x7C00002E:
                continue
            ra = (lw >> 16) & 31
            for k in range(off - 12, max(off - 64, -4), -4):
                w = u32(data, k)
                if (w >> 26) == 14 and ((w >> 21) & 31) == ra:  # addi rA,rB,lo
                    r = at.get((ci, k + 2))
                    if r and r[0] == R_ADDR16_LO and r[1] not in code:
                        # Bound check `cmplwi rI,N` (a few instructions up) gives N+1 entries.
                        count = None
                        rl = u32(data, off - 12)
                        if (rl >> 26) == 21:  # rlwinm r0,rI,2,0,29: index register rI
                            ri = (rl >> 21) & 31
                            for q in range(off - 16, max(off - 80, -4), -4):
                                c = u32(data, q)
                                if (c >> 26) == 18 or c == 0x4E800421:  # a call clobbers rI: no bound check
                                    break
                                if (c >> 26) == 10 and ((c >> 23) & 7) == 0 and ((c >> 16) & 31) == ri                                         and (u32(data, q + 4) >> 26) == 16:  # cmplwi rI,N + bc to default
                                    count = (c & 0xFFFF) + 1
                                    break
                        tables.append((ci, off, r[1], r[2], count))
                    break
    for ci, boff, ds, toff, count in tables:
        k = toff
        while count is None or k < toff + 4 * count:
            r = at.get((ds, k))
            if not r or r[0] != R_ADDR32 or r[1] != ci:
                break
            if (ds, k) != (ds, toff) and any(t[2] == ds and t[3] == k for t in tables):
                break  # next table starts here
            # entries of one switch jump near their bctr
            if abs(r[2] - boff) > 0x10000:
                break
            table_slots.add((ds, k))
            k += 4

    entries = {ci: set() for ci in code}
    for p, o in ((rel["prolog_sec"], rel["prolog"]), (rel["epilog_sec"], rel["epilog"]), (rel["unres_sec"], rel["unresolved"])):
        if p in code:
            entries[p].add(o)
    jump = {ci: set() for ci in code}
    addr32 = {ci: set() for ci in code}
    for s, o, t, ds, do in relocs:
        if ds not in code:
            continue
        if t in (R_REL24,):
            entries[ds].add(do)
        elif t == R_ADDR32:
            if (s, o) in table_slots:
                jump[ds].add(do)
            else:
                addr32[ds].add(do)
        elif t == R_ADDR16_LO:
            entries[ds].add(do)
    # A code pointer that equals a switch case label is another reference to that label.
    for ci in code:
        entries[ci] |= addr32[ci] - jump[ci]
    # Resolved bl inside a code section (no reloc): target = pc + disp.
    for ci in code:
        s = secs[ci]
        data = raw[s["file_off"]:s["file_off"] + s["size"]]
        for off in range(0, len(data) - 3, 4):
            w = u32(data, off)
            if (w & 0xFC000003) == 0x48000001 and (ci, off) not in at:
                d = w & 0x03FFFFFC
                if d & 0x02000000:
                    d -= 0x04000000
                t = off + d
                if 0 <= t < s["size"]:
                    entries[ci].add(t)

    for ci, offs in (extra or {}).items():
        if ci in entries:
            entries[ci] |= offs
    # Prologue right after a terminator: blr / b (no link) / bctr / padding, then stwu r1 or mflr r0.
    if heuristics:
        for ci in code:
            s = secs[ci]
            data = raw[s["file_off"]:s["file_off"] + s["size"]]
            for off in range(4, len(data) - 3, 4):
                w = u32(data, off)
                if (w & 0xFFFF0000) != 0x94210000 and w != 0x7C0802A6:
                    continue
                prev = u32(data, off - 4)
                if prev in (0x4E800020, 0x4E800420, 0) or ((prev & 0xFC000003) == 0x48000000 and prev != 0x48000004):
                    if off not in jump[ci]:
                        entries[ci].add(off)

    result = {}
    for ci in code:
        size = secs[ci]["size"]
        starts = sorted(e for e in entries[ci] if 0 <= e < size and e % 4 == 0)
        if not starts or starts[0] != 0:
            starts.insert(0, 0)
        # Hand-written (Project+) code branches into the middle of other functions, e.g. a shared
        # epilogue: split the target function there (the recompiler emits a fall-through call).
        s = secs[ci]
        data = raw[s["file_off"]:s["file_off"] + size]
        while True:
            import bisect
            added = set()
            for i, st in enumerate(starts):
                end = starts[i + 1] if i + 1 < len(starts) else size
                for off in range(st, end, 4):
                    w = u32(data, off)
                    op = w >> 26
                    if op == 18 and (w & 3) == 0:  # b
                        d = w & 0x03FFFFFC
                        d -= 0x04000000 if d & 0x02000000 else 0
                    elif op == 16 and (w & 3) == 0:  # bc
                        d = w & 0xFFFC
                        d -= 0x10000 if d & 0x8000 else 0
                    else:
                        continue
                    if (ci, off) in at:
                        continue  # relocated: target is in another section/module
                    t = off + d
                    if 0 <= t < size and not (st <= t < end) and t not in jump[ci]:
                        j = bisect.bisect_right(starts, t) - 1
                        if starts[j] != t:
                            added.add(t)
            if not added:
                break
            starts = sorted(set(starts) | added)
        funcs = {}
        for i, st in enumerate(starts):
            end = starts[i + 1] if i + 1 < len(starts) else size
            funcs[st] = end - st
        result[ci] = {"funcs": funcs, "jump_targets": jump[ci]}
    return result


def validate(disc, cfg):
    all_raw = {p.stem: p.read_bytes() for p in (disc / "files" / "module").glob("*.rel")}
    tot = exact = missing = extra = 0
    jt_tot = jt_hit = 0
    worst = []
    for rel_dir in sorted((cfg / "rels").iterdir(), key=lambda q: q.name.lower()):  # Windows order on every OS
        name = rel_dir.name
        raw = (disc / "files" / "module" / f"{name}.rel").read_bytes()
        rel = parse_rel(raw)
        present = [s for s in rel["sections"] if s["size"]]
        names = {sec["index"]: n for sec, (n, _, _) in zip(present, read_splits_sections(rel_dir / "splits.txt"))}
        by_name = {v: k for k, v in names.items()}
        truth = {}
        jt_truth = {}
        for s in read_symbols(rel_dir / "symbols.txt"):
            if s["type"] == "function" and s["size"] and s["section"] in by_name:
                truth.setdefault(by_name[s["section"]], {})[s["addr"]] = s["size"]
            if s["name"].startswith("jumptable_"):
                jt_truth.setdefault(s["section"], []).append((s["addr"], s["size"]))
        got = discover(raw, foreign_targets(raw, [r for n, r in all_raw.items() if n != name]),
                       heuristics=HEUR)
        m_miss = m_extra = 0
        for ci, t in truth.items():
            g = got.get(ci, {"funcs": {}})["funcs"]
            for a, z in t.items():
                tot += 1
                if a not in g:
                    missing += 1
                    m_miss += 1
                elif g[a] >= z and g[a] - z <= 0x20:  # trailing padding allowed
                    exact += 1
            m_extra += sum(1 for a in g if a not in t)
        extra += m_extra
        # jump targets: every word of every decomp table must be found
        for sec_name, tabs in jt_truth.items():
            si = by_name[sec_name]
            for addr, size in tabs:
                for k in range(size // 4):
                    jt_tot += 1
                    hit = False
                    for s2, o, tt, ds, do in self_relocs(raw, rel):
                        if s2 == si and o == addr + 4 * k and ds in got and do in got[ds]["jump_targets"]:
                            hit = True
                            break
                    jt_hit += hit
        if m_miss or m_extra:
            worst.append((m_miss + m_extra, name, m_miss, m_extra))
    print(f"functions: {tot} truth, {exact} exact, {missing} missing, {extra} extra; jump targets {jt_hit}/{jt_tot}")
    for w in sorted(worst, reverse=True)[:12]:
        print("  ", w[1], "missing", w[2], "extra", w[3])


HEUR = True
if __name__ == "__main__":
    HEUR = "--no-heur" not in sys.argv
    validate(Path(sys.argv[1]), Path(sys.argv[2]))
