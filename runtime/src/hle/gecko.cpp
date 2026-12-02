// Host-side Gecko codehandler for Project+ (RSBE01.GCT + BOOST.GCT).
//
// The code lists live in guest RAM and are walked there: codes take their own guest addresses
// (46/4E: ba/po = next line + offset, stored into game memory and read back by the game's asm),
// and the MultiGCT / lavaInjectLoader PULSEs redirect the code pointer (r15 + r4).
//   RSBE01.GCT -> GCT_BASE = 0x80566528, its console address: GCTRealMate assembled relative bl
//                 for it. Loaded at the first engine run (boot hook, after __start cleared .bss).
//   BOOST.GCT  -> 0x80550010 by the game itself (MultiGCT C2 in startSequence, SD read: hle/sd.cpp).
// Run points (as on console): the guest codehandler address 0x800018A8 is this engine (the
// spliced Syringe C2s call it after memory init and after each REL link), plus the Hooktype
// slot: end of VISetNextFrameBuffer (VBI) or of __AXNextFrame, whichever currently holds
// `b 0x800018A8` in RAM (codes swap it).
//
// Code patches (C2, C6, writes into code) are static: PM_GECKO_RECORD=<path> lists every one
// seen, tools/prelink.py --gecko bakes them into the image (C2 spliced inline by the
// recompiler). Here they only go to RAM (Hooktype reads its slots back); PM_GECKO_LOG=1 logs them.
//   C0 blocks with real logic (they call game functions): skipped until they are recompiled.
// Console addresses inside a linked module's heap copy are redirected to its pre-linked home.
#include "gecko.h"

#ifdef PM_PPLUS
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <vector>
#include "ppc_recomp_shared.h"
#include "hooks.h"
#include "../guest_call.h"
#include "brawl_symbols.h"
#include "../memory.h"
#include "../mod_paths.h"

namespace fs = std::filesystem;
extern fs::path g_root;

namespace
{
    constexpr uint32_t GCT_BASE = 0x80566528;  // RSBE01.GCT: console address (GCTRealMate.ini -b), in DOL .bss
    constexpr uint32_t BOOST_INFO = 0x80550000, BOOST_BASE = 0x80550010;
    constexpr uint32_t CODEHANDLER = 0x800018A8;
    constexpr uint32_t VI_SLOT = 0x801E9A2C, AX_SLOT = 0x80200984; // last instruction (blr) of each function

    bool loaded = false, logAll = false;
    uint32_t gr[16];
    struct Repeat { uint32_t count, addr; } rep[16];
    std::set<uint64_t> logged;   // (kind << 32 | addr) reported once
    uint32_t runs = 0;
    const char* runPoint = "";
    uint32_t curLine = 0, prevLine = 0;
    FILE* record = nullptr;            // PM_GECKO_RECORD=<path>: code patches seen, for the static recompile
    std::set<std::pair<uint32_t, uint32_t>> recorded;
    uint32_t bisectLo = 0, bisectHi = 0; // PM_GECKO_SKIP=lo-hi: RSBE01.GCT byte offsets not executed (bisecting)

    uint32_t BranchTo(uint32_t from, uint32_t to) { return 0x48000000 | ((to - from) & 0x03FFFFFC); }

    bool Mapped(uint32_t a, uint32_t n)
    {
        auto in = [&](uint32_t lo, uint32_t size) { return a - lo < size && a - lo + n <= size; };
        return in(mem::MEM1_BASE, mem::MEM1_SIZE) || in(mem::MEM2_BASE, mem::MEM2_SIZE) ||
               in(mem::MEM1_MIRROR, mem::MEM1_SIZE) || in(mem::MEM2_MIRROR, mem::MEM2_SIZE) ||
               in(mem::HOMES_BASE, mem::HOMES_SIZE);
    }

    bool IsDolText(uint32_t a) { return a >= 0x80004000 && a < 0x80406000; }

    void LogOnce(uint32_t kind, uint32_t addr, const char* fmt, ...)
    {
        if (!logged.insert((uint64_t(kind) << 32) | addr).second && !logAll)
            return;
        va_list ap;
        va_start(ap, fmt);
        std::fprintf(stderr, "[gecko:%s] ", runPoint);
        std::vfprintf(stderr, fmt, ap);
        std::fputc('\n', stderr);
        va_end(ap);
    }

    // One line per distinct patch: "C2 site block lines" / "C6 site target" / "W addr size value".
    void Record(uint32_t key, uint32_t a, const char* fmt, ...)
    {
        if (!record || !recorded.insert({ key, a }).second)
            return;
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(record, fmt, ap);
        va_end(ap);
        std::fprintf(record, " %s\n", runPoint);
        std::fflush(record);
    }

    // Console address -> where the data really lives; false = not accessible.
    bool Resolve(uint32_t& a, uint32_t n, bool write, uint32_t value)
    {
        const uint32_t orig = a | (a < 0x01800000 ? 0x80000000 : 0);
        if (a < 0x01800000)
            a |= 0x80000000; // physical / IBAT alias
        uint32_t home;
        bool exec = false;
        if (ModuleHeapToHome(a, home, exec))
            a = home;
        else
            exec = IsDolText(a);
        if (!Mapped(a, n))
        {
            LogOnce(1, a, "%s unmapped %08X (code at %08X)", write ? "write to" : "read from", a, curLine);
            return false;
        }
        if (write && exec)
        {
            if (logAll)
                LogOnce(2, a, "code write %08X = %08X (%u bytes)", a, value, n);
            Record(value ^ (n << 28), orig, "W %08X %u %08X", orig, n, value);
        }
        return true;
    }

    uint32_t R8(uint32_t a) { return Resolve(a, 1, false, 0) ? mem::base[a] : 0; }
    uint32_t R16(uint32_t a) { return Resolve(a, 2, false, 0) ? mem::Read16(a) : 0; }
    uint32_t R32(uint32_t a) { return Resolve(a, 4, false, 0) ? mem::Read32(a) : 0; }
    void W8(uint32_t a, uint32_t v) { if (Resolve(a, 1, true, v & 0xFF)) mem::base[a] = uint8_t(v); }
    void W16(uint32_t a, uint32_t v) { if (Resolve(a, 2, true, v & 0xFFFF)) mem::Write16(a, uint16_t(v)); }
    void W32(uint32_t a, uint32_t v) { if (Resolve(a, 4, true, v)) mem::Write32(a, v); }
    uint32_t RSize(uint32_t a, uint32_t size) { return size == 0 ? R8(a) : size == 1 ? R16(a) : R32(a); }
    void WSize(uint32_t a, uint32_t size, uint32_t v) { size == 0 ? W8(a, v) : size == 1 ? W16(a, v) : W32(a, v); }

    float F(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
    uint32_t U(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }

    uint32_t Op(uint32_t t, uint32_t x, uint32_t y)
    {
        switch (t)
        {
        case 0: return x + y;
        case 1: return x * y;
        case 2: return x | y;
        case 3: return x & y;
        case 4: return x ^ y;
        case 5: return y & 32 ? 0 : x << (y & 31);
        case 6: return y & 32 ? 0 : x >> (y & 31);
        case 7: return (x << (y & 31)) | (x >> ((32 - (y & 31)) & 31));
        case 8: return uint32_t(int32_t(x) >> (y & 32 ? 31 : y & 31));
        case 9: return U(F(x) + F(y));
        case 10: return U(F(x) * F(y));
        }
        return x;
    }

    uint32_t gctSize = 0; // RSBE01.GCT bytes in RAM

    bool Load(const fs::path& p, uint32_t at, uint32_t limit)
    {
        std::ifstream in(p, std::ios::binary);
        std::vector<char> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (d.size() < 16 || d.size() > limit)
        {
            std::fprintf(stderr, "gecko: cannot load %s (%zu bytes)\n", p.string().c_str(), d.size());
            return false;
        }
        memcpy(mem::Host(at), d.data(), d.size());
        if (at == GCT_BASE)
            gctSize = uint32_t(d.size());
        return true;
    }

    fs::path GctDir()
    {
        return modpaths::Pf().parent_path();
    }

    void EnsureLoaded()
    {
        if (loaded)
            return;
        loaded = true;
        logAll = std::getenv("PM_GECKO_LOG") != nullptr;
        if (const char* rp = std::getenv("PM_GECKO_RECORD"))
            record = std::fopen(rp, "w");
        if (const char* sk = std::getenv("PM_GECKO_SKIP"))
            std::sscanf(sk, "%x-%x", &bisectLo, &bisectHi);
        if (Load(GctDir() / "RSBE01.GCT", GCT_BASE, 0x80590000 - GCT_BASE))
            std::printf("gecko: RSBE01.GCT at %08X\n", GCT_BASE);
        if (std::getenv("PM_WATCH_GCT")) // debugging: the first guest write into the list faults
        {
            mem::Protect((GCT_BASE + 0xFFF) & ~0xFFFu, 0x80580000 - ((GCT_BASE + 0xFFF) & ~0xFFFu), false);
        }
        // The launcher (hooktype 1) patches the VBI slot before the game starts.
        mem::Write32(VI_SLOT, BranchTo(VI_SLOT, CODEHANDLER));
    }

    // C0 blocks. Returns the next code address. r15 = block start, r4 = block length on entry;
    // the handler continues at r15 + r4.
    uint32_t RunC0(uint32_t blk, uint32_t lines)
    {
        uint32_t len = lines * 8;
        auto w = [&](uint32_t i) { return mem::Read32(blk + i * 4); };
        // MultiGCT: lis r15,0x8055; li r4,0x18; blr -> continue in BOOST.GCT.
        if (lines == 2 && w(0) == 0x3DE08055 && w(1) == 0x38800018 && w(2) == 0x4E800020)
            return 0x80550018;
        // lavaInjectLoader: jump to the pending inject GCT at [0x800017F4] (if valid), clear it.
        if (lines == 5 && w(0) == 0x819F17F4)
        {
            uint32_t g = mem::Read32(0x800017F4);
            uint32_t hi = (g & 0xEC000000) >> 16;
            if (hi != 0x8000)
                return blk + len;
            mem::Write32(0x800017F4, 0);
            std::printf("gecko: inject code list at %08X\n", g);
            return g + 8;
        }
        // lavaInjectLoader return stub appended to each inject GCT: lwz r15,0x17F0(r31); li r4,0; blr
        // -> back into the main list at the address its 4C code stored at 0x800017F0.
        if (lines == 2 && w(0) == 0x81FF17F0 && w(1) == 0x38800000 && w(2) == 0x4E800020)
            return mem::Read32(0x800017F0);
        // Hardware-only blocks (icbi/isync, IBAT setup): nothing to do on the host.
        bool hwOnly = true;
        for (uint32_t i = 0; i < lines * 2 && hwOnly; i++)
        {
            uint32_t ins = w(i), op = ins >> 26, xo = (ins >> 1) & 0x3FF;
            hwOnly = op == 15 || op == 24 || op == 14 || ins == 0x4E800020 || ins == 0 || ins == 0x4C00012C ||
                     (op == 31 && (xo == 467 || xo == 982 || xo == 54 || xo == 598)); // mtspr icbi dcbst sync
        }
        if (hwOnly)
            return blk + len;
        // Recompiled (prelink registers RSBE01's C0 blocks as functions): call it like the
        // codehandler (r15 = block, r4 = length; it continues at r15 + r4), on the guest stack
        // below the current frame with a copy of the thread context.
        if (blk >= 0x80550010 && blk < 0x80590000) // BOOST.GCT (0x80550010) or RSBE01.GCT
            if (PPCFunc* fn = PPC_LOOKUP_FUNC(mem::base, blk))
            {
                PPCContext c = *g_currentCtx;
                c.r1.u64 = (c.r1.u32 - 0x400) & ~0xFu;
                c.r15.u64 = blk;
                c.r4.u64 = len;
                c.r31.u64 = 0x80000000; // codehandler base (blocks use 0x17F0(r31) / 0x17F4(r31))
                c.lr = 0;
                fn(c, mem::base);
                return c.r15.u32 + c.r4.u32;
            }
        LogOnce(3, blk, "C0 block at %08X (%u lines) skipped: needs recompiling", blk, lines);
        return blk + len;
    }

    // Walk one code list from `pc` (first code after the 8-byte header) to F0.
    void RunList(uint32_t pc)
    {
        uint32_t ba = 0x80000000, po = 0x80000000;
        uint32_t skip = 0; // if-stack: bit set = that level is false; execute while 0
        for (int guard = 0; guard < 200000; guard++)
        {
            if (!Mapped(pc, 8))
            {
                std::fprintf(stderr, "gecko: code pointer %08X out of RAM\n", pc);
                return;
            }
            uint32_t a = mem::Read32(pc), v = mem::Read32(pc + 4);
            uint32_t line = pc;
            prevLine = curLine;
            curLine = line;
            pc += 8;
            uint32_t t = a >> 24;
            if (t >= 0xF0)
            {
                if (t == 0xF0)
                    return;
                LogOnce(4, line, "unsupported code %08X %08X at %08X (previous line %08X)", a, v, line, prevLine);
                return;
            }
            bool usePo = (t & 0x10) != 0;
            uint32_t ct = t & 0xEE;
            uint32_t base = usePo ? po : ba;
            uint32_t addr = base + (a & 0x01FFFFFF);
            bool bisected = line - GCT_BASE >= bisectLo && line - GCT_BASE < bisectHi;
            bool exec = skip == 0 && !bisected;

            switch (ct)
            {
            // --- RAM writes
            case 0x00:
                if (exec) for (uint32_t i = 0, n = (v >> 16) + 1; i < n; i++) W8(addr + i, v);
                break;
            // The codehandler aligns 16/32-bit writes (rlwinm r12,r12,0,0,30 / 0,0,29): REX writes
            // 04 at 8007935A and the console stores at 80079358.
            case 0x02:
                if (exec) for (uint32_t i = 0, n = (v >> 16) + 1; i < n; i++) W16((addr & ~1u) + i * 2, v);
                break;
            case 0x04:
                if (exec) W32(addr & ~3u, v);
                break;
            case 0x06:
                if (exec) for (uint32_t i = 0; i < v; i++) W8(addr + i, mem::base[pc + i]);
                pc += (v + 7) & ~7u;
                break;
            case 0x08:
            {
                uint32_t a2 = mem::Read32(pc), v2 = mem::Read32(pc + 4);
                pc += 8;
                if (!exec) break;
                uint32_t size = a2 >> 28, n = ((a2 >> 16) & 0xFFF) + 1, step = a2 & 0xFFFF, val = v;
                for (uint32_t i = 0; i < n; i++, addr += step, val += v2)
                    WSize(addr, size, val);
                break;
            }
            // --- ifs
            case 0x20: case 0x22: case 0x24: case 0x26:
            case 0x28: case 0x2A: case 0x2C: case 0x2E:
            {
                if (a & 1)
                    skip >>= 1; // endif first
                exec = skip == 0 && !bisected;
                addr &= ~1u;
                bool cond = false;
                if (exec)
                {
                    if (ct < 0x28)
                    {
                        uint32_t m = R32(addr);
                        cond = ct == 0x20 ? m == v : ct == 0x22 ? m != v : ct == 0x24 ? m > v : m < v;
                    }
                    else
                    {
                        uint32_t m = R16(addr) & ~(v >> 16) & 0xFFFF, y = v & 0xFFFF;
                        cond = ct == 0x28 ? m == y : ct == 0x2A ? m != y : ct == 0x2C ? m > y : m < y;
                    }
                }
                skip = (skip << 1) | (cond ? 0 : 1);
                break;
            }
            // --- base address / pointer
            case 0x40: case 0x42: case 0x44: case 0x46:
            case 0x48: case 0x4A: case 0x4C: case 0x4E:
            {
                if (!exec) break;
                bool toPo = ct >= 0x48;
                uint32_t& reg = toPo ? po : ba;
                uint32_t op = ct & 0x06;
                if (op == 0x06)
                {
                    reg = pc + int16_t(a & 0xFFFF); // next line + offset
                    break;
                }
                uint32_t x = v;
                if ((a >> 16) & 1) x += base;
                if ((a >> 12) & 1) x += gr[a & 0xF];
                bool add = (a >> 20) & 1;
                if (op != 0x02 && x < 0x01800000)
                    x |= 0x80000000; // load/store address without the 0x80 prefix (GCTRealMate ".BA->$80585520" = 44000000 00585520)
                if (op == 0x00) { uint32_t m = R32(x); reg = add ? reg + m : m; }
                else if (op == 0x02) reg = add ? reg + x : x;
                else
                {
                    W32(x, reg);
                    if (reg >= 0x80550000 && reg < 0x80590000) // pointer into the code lists: a called block
                        Record(0xF0000000, reg, "F %08X", reg);
                }
                break;
            }
            // --- repeat / goto
            case 0x60:
                if (exec) rep[v & 0xF] = { a & 0xFFFF, pc };
                break;
            case 0x62:
                if (exec && rep[v & 0xF].count)
                {
                    rep[v & 0xF].count--;
                    pc = rep[v & 0xF].addr;
                }
                break;
            case 0x66:
            {
                uint32_t mode = (a >> 20) & 0xF;
                if (mode == 2 || (mode == 0 && exec) || (mode == 1 && !exec))
                    pc += int16_t(a & 0xFFFF) * 8;
                break;
            }
            // --- Gecko registers
            case 0x80:
                if (exec)
                {
                    uint32_t x = v + (((a >> 16) & 1) ? base : 0);
                    gr[a & 0xF] = ((a >> 20) & 1) ? gr[a & 0xF] + x : x;
                }
                break;
            case 0x82:
                if (exec) gr[a & 0xF] = RSize(v + (((a >> 16) & 1) ? base : 0), (a >> 20) & 0xF);
                break;
            case 0x84:
                if (exec)
                {
                    uint32_t size = (a >> 20) & 0xF, x = v + (((a >> 16) & 1) ? base : 0);
                    for (uint32_t i = 0, n = ((a >> 4) & 0xFFF) + 1; i < n; i++)
                        WSize(x + (i << size), size, gr[a & 0xF]);
                }
                break;
            case 0x86:
            case 0x88:
                if (exec)
                {
                    // Y&1: [grN] = [grN] op ..., else grN = grN op ...; Y&2: the operand (XXXXXXXX for 86,
                    // grM for 88) is a pointer. P+'s input tracker relies on the [grN] store (grN stays a
                    // pointer it steps through with 80 adds).
                    uint32_t n = a & 0xF, y = (a >> 16) & 0xF;
                    uint32_t o = ct == 0x86 ? v : gr[v & 0xF];
                    if (y & 2) o = R32(o);
                    if (y & 1) W32(gr[n], Op((a >> 20) & 0xF, R32(gr[n]), o));
                    else gr[n] = Op((a >> 20) & 0xF, gr[n], o);
                }
                break;
            case 0x8A:
            case 0x8C:
                if (exec)
                {
                    uint32_t len = (a >> 8) & 0xFFFF, n = (a >> 4) & 0xF, m = a & 0xF;
                    uint32_t src = gr[n], dst = m == 0xF ? base : gr[m];
                    if (ct == 0x8A) dst += v; else src += v;
                    for (uint32_t i = 0; i < len; i++)
                        W8(dst + i, R8(src + i));
                }
                break;
            // --- asm
            case 0xC0:
                pc = exec ? RunC0(pc, v) : pc + v * 8;
                break;
            case 0xC2:
                if (exec)
                {
                    if (logAll)
                        LogOnce(5, addr, "C2 insert at %08X (%u lines)", addr, v);
                    Record(pc, addr | 0x80000000, "C2 %08X %08X %u", addr | 0x80000000, pc, v);
                }
                pc += v * 8;
                break;
            case 0xC6:
                if (exec)
                {
                    if (logAll)
                        LogOnce(5, addr, "C6 branch %08X -> %08X", addr, v);
                    Record(0xC6000000, addr | 0x80000000, "C6 %08X %08X", addr | 0x80000000, v);
                    W32(addr, BranchTo(addr, v));
                }
                break;
            // --- terminators
            case 0xE0:
                skip = 0;
                if (v >> 16) ba = v & 0xFFFF0000;
                if (v & 0xFFFF) po = v << 16;
                break;
            case 0xE2:
            {
                skip >>= (a & 0xFF);
                if ((a >> 20) & 1)
                    skip ^= 1; // else
                if (v >> 16) ba = v & 0xFFFF0000;
                if (v & 0xFFFF) po = v << 16;
                break;
            }
            default:
                LogOnce(4, line, "unsupported code %08X %08X at %08X", a, v, line);
                return;
            }
        }
        std::fprintf(stderr, "gecko: code list did not terminate (pc %08X)\n", pc);
    }

    bool Disabled() { static const bool d = std::getenv("PM_NO_GECKO") != nullptr; return d; }

    // PM_PROBE_ADDR=<guest hex> (debug): log when that word changes across a codehandler run or a utRelocate.
    uint32_t ProbeAddr() { static const uint32_t a = std::getenv("PM_PROBE_ADDR") ? uint32_t(std::strtoul(std::getenv("PM_PROBE_ADDR"), nullptr, 16)) : 0; return a; }
    uint32_t probeLast = 0xFFFFFFFF;
    void ProbeCheck(const char* where)
    {
        static const char* lastWhere = "";
        if (const uint32_t a = ProbeAddr())
        {
            const uint32_t v = mem::Read32(a);
            if (v != probeLast || std::strcmp(where, lastWhere) || runs % 600 == 0)
                std::printf("[probe] %08X = %08X after %s (run %u)\n", a, v, where, runs), probeLast = v, lastWhere = where;
        }
    }

    void Run(const char* point)
    {
        if (Disabled())
            return;
        EnsureLoaded();
        runPoint = point;
        runs++;
        static const bool watch = std::getenv("PM_WATCH_GCT") != nullptr;
        if (watch)
            mem::Protect((GCT_BASE + 0xFFF) & ~0xFFFu, 0x80580000 - ((GCT_BASE + 0xFFF) & ~0xFFFu), true);
        RunList(GCT_BASE + 8);
        if (watch)
            mem::Protect((GCT_BASE + 0xFFF) & ~0xFFFu, 0x80580000 - ((GCT_BASE + 0xFFF) & ~0xFFFu), false);
        ProbeCheck(point);
    }
}

namespace
{
    // Guest codehandler entry (spliced Syringe hooks: after memory init, after each REL link).
    void GuestCodehandler(PPCContext& ctx, uint8_t* base)
    {
        (void)ctx; (void)base;
        Run(runs == 0 ? "boot" : "hook");
        if (runs != 1)
            return;
        // Heap sizes from MemoryLayout.asm (data writes).
        std::printf("gecko: boot run: FighterXResource1 %X, FighterXResource2 %X, Stage %X, Sound %X, Menu %X\n",
            mem::Read32(0x80421B44), mem::Read32(0x80421B54), mem::Read32(0x80421D64), mem::Read32(0x804217B4), mem::Read32(0x80422384));
    }
}

// The guest codehandler address is a (one-word, zero) function in the image; this replaces it.
HOOK(800018A8) { GuestCodehandler(ctx, base); }

namespace gecko
{
    // The table slot exists once prelink --gecko adds the low code range (0x80001800); a first
    // bootstrap run (no Gecko record yet, code from 0x80004000) runs the engine from the hook slots only.
    void Install()
    {
        if (CODEHANDLER >= PPC_CODE_BASE)
            PPC_LOOKUP_FUNC(mem::base, CODEHANDLER) = sub_800018A8;
    }
    void OnRetraceHookSlot()
    {
        // Bootstrap build (no baked boot hook calls the codehandler yet): start the engine on the
        // first retrace; loading presets the VI slot, so it then runs every frame and records.
        if (!loaded && CODEHANDLER < PPC_CODE_BASE)
            Run("boot");
        if (mem::Read32(VI_SLOT) == BranchTo(VI_SLOT, CODEHANDLER))
            Run("vbi");
    }
    void OnAxHookSlot() { if (mem::Read32(AX_SLOT) == BranchTo(AX_SLOT, CODEHANDLER)) Run("ax"); }

}


// The SD driver (VF) init clears its work area, which starts exactly at the code list's console
// address. Keep the list (and its run-once flags) and the data P+ keeps after it (Physics.asm
// table pointer 80585520, pointers at 80585380) across it: every byte that was set before.
HLE_DECLARE_ORIG(fn_803E9814);
HLE(fn_803E9814)
{
    constexpr uint32_t KEEP_END = 0x80590000;
    std::vector<uint8_t> keep(mem::Host(GCT_BASE), mem::Host(KEEP_END));
    HLE_ORIG(fn_803E9814)(ctx, base);
    uint8_t* p = mem::Host(GCT_BASE);
    for (size_t i = 0; i < keep.size(); i++)
        if (keep[i])
            p[i] = keep[i];
}

HLE_DECLARE_ORIG(__AXNextFrame);
HLE(__AXNextFrame)
{
    HLE_ORIG(__AXNextFrame)(ctx, base);
    gecko::OnAxHookSlot();
}

// utRelocate::utRelocate(u8* data, u32 size) adds the file's base to every pointer slot. Codes write fixed addresses
// inside resident files every run (REX BOOST.GCT: "06FAB434 00000008 00070100 80540F20" puts subroutine calls to its
// own PSA scripts into Fighter.pac). A run between a file's read and its relocation turns those into code pointer +
// base (80540F20 -> 014E0B40); the next run fixes them, but a fighter that starts its script in that frame reads the
// bad pointer (forge #15: crash at match start, acCmdInterpreter::systemCmdFuncCall). On console the codehandler
// almost never lands in that window. Run the codes right after every relocation, so the bad values never survive.
HLE_DECLARE_ORIG(__ct__10utRelocateFPUcUl);
HLE(__ct__10utRelocateFPUcUl)
{
    HLE_ORIG(__ct__10utRelocateFPUcUl)(ctx, base);
    if (runs && !Disabled()) // engine started (the boot run loads the lists)
    {
        const uint32_t r3 = ctx.r3.u32; // the constructor returns this
        Run("reloc");
        ctx.r3.u64 = r3;
    }
}
#else
namespace gecko
{
    void Install() {}
    void OnRetraceHookSlot() {}
    void OnAxHookSlot() {}
}
#endif
