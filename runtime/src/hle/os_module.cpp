// REL modules are pre-linked (tools/prelink.py): code and data live at fixed "home" addresses and
// the recompiled code references those. The game still loads each .rel into a heap and calls
// OSLink on it; here the module is (re)activated at its home instead:
//   - home .data/.rodata/etc reset from the pristine pre-linked image, .bss zeroed
//   - the header's section table / prolog / epilog / unresolved point at the homes
//   - the header joins the OS module list (OS_MODULE_LIST 0x800030C8/0x800030CC)
// No relocation happens at runtime; the heap copy of the module is never executed.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <vector>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../loader.h"
#include "../memory.h"
#include "gecko.h"

namespace fs = std::filesystem;
extern fs::path g_root;

namespace
{
    struct Sec { uint32_t index, home, size, flags; };
    struct Module { uint32_t hash, prolog, epilog, unresolved; std::vector<Sec> secs; };
    // Per module ID, its pre-linked variants (P+ ships several RELs per ID); the primary comes first.
    std::map<uint32_t, std::vector<Module>> modules;

    // Linked module header -> its sections' heap ranges and homes.
    struct HeapMap { uint32_t heap, size, home; bool exec; };
    std::map<uint32_t, std::vector<HeapMap>> heapMaps;

    constexpr uint32_t MODULE_LIST_HEAD = 0x800030C8, MODULE_LIST_TAIL = 0x800030CC;
    // OSModuleHeader
    constexpr uint32_t H_ID = 0x0, H_NEXT = 0x4, H_PREV = 0x8, H_NUM_SECTIONS = 0xC, H_SECTION_INFO = 0x10;
    constexpr uint32_t H_PROLOG = 0x34, H_EPILOG = 0x38, H_UNRESOLVED = 0x3C;

    uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

    void LoadLayout()
    {
        std::ifstream in(g_root / "assets" / PM_IMAGE ".layout.bin", std::ios::binary);
        std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (d.size() < 4)
        {
            std::fprintf(stderr, "os_module: missing assets/" PM_IMAGE ".layout.bin (run tools/prelink.py)\n");
            return;
        }
        const uint8_t* p = d.data();
        uint32_t count = Be32(p); p += 4;
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t id = Be32(p), hash = Be32(p + 4), prolog = Be32(p + 8), epilog = Be32(p + 12), unres = Be32(p + 16), n = Be32(p + 20);
            p += 24;
            Module m{ hash, prolog, epilog, unres, {} };
            for (uint32_t s = 0; s < n; s++, p += 16)
                m.secs.push_back({ Be32(p), Be32(p + 4), Be32(p + 8), Be32(p + 12) });
            modules[id].push_back(std::move(m));
        }
    }

    // Same as tools/prelink.py rel_hash(): FNV-1a over non-bss section bytes, then each import's
    // relocation list through R_DOLPHIN_END, read from the loaded (unrelocated) buffer.
    bool Hash(uint32_t hdr, uint32_t& out)
    {
        uint32_t h = 0x811C9DC5;
        auto add = [&](uint32_t addr, uint32_t size) {
            const uint8_t* p = mem::Host(addr);
            for (uint32_t i = 0; i < size; i++)
                h = (h ^ p[i]) * 0x01000193;
        };
        uint32_t n = mem::Read32(hdr + H_NUM_SECTIONS), info = mem::Read32(hdr + H_SECTION_INFO);
        if (info >= 0x80000000)
            return false; // linked before: offsets were rewritten to homes
        for (uint32_t i = 0; i < n; i++)
        {
            uint32_t off = mem::Read32(hdr + info + i * 8) & ~1u, size = mem::Read32(hdr + info + i * 8 + 4);
            if (off && size)
                add(hdr + off, size);
        }
        uint32_t imp = mem::Read32(hdr + 0x28), impSize = mem::Read32(hdr + 0x2C);
        for (uint32_t k = 0; k < impSize / 8; k++)
        {
            uint32_t list = hdr + mem::Read32(hdr + imp + k * 8 + 4), end = list;
            while (mem::base[end + 2] != 203) // R_DOLPHIN_END
                end += 8;
            add(list, end + 8 - list);
        }
        out = h;
        return true;
    }

    bool Link(uint32_t hdr, uint32_t bss)
    {
        if (modules.empty())
            LoadLayout();
        uint32_t id = mem::Read32(hdr + H_ID);
        auto it = modules.find(id);
        if (it == modules.end())
        {
            std::fprintf(stderr, "OSLink: unknown module id %u at %08X\n", id, hdr);
            return false;
        }
        const Module* pick = &it->second.front();
        if (it->second.size() > 1)
        {
            uint32_t h = 0;
            bool hashed = Hash(hdr, h);
            pick = nullptr;
            for (const auto& v : it->second)
                if (hashed && v.hash == h)
                    pick = &v;
            if (!pick)
            {
                std::fprintf(stderr, "OSLink: module %u at %08X matches no pre-linked variant (hash %08X)\n", id, hdr, h);
                return false;
            }
        }
        const Module& m = *pick;

        // Modules homed at their console address (Project+ fixed modules) must have been loaded there.
        {
            uint32_t n = mem::Read32(hdr + H_NUM_SECTIONS), inf = mem::Read32(hdr + H_SECTION_INFO);
            for (const auto& s : m.secs)
            {
                if (s.home >= mem::HOMES_BASE || inf >= 0x80000000 || s.index >= n)
                    continue;
                uint32_t where = (s.flags & 2) ? bss : hdr + (mem::Read32(hdr + inf + s.index * 8) & ~1u);
                if (where != s.home)
                {
                    std::fprintf(stderr, "OSLink: FATAL module %u section %u loaded at %08X, pre-linked for %08X\n", id, s.index, where, s.home);
                    for (uint32_t i = 0; i < n; i++)
                        std::fprintf(stderr, "  section %u: RAM table %08X size %08X\n", i, mem::Read32(hdr + inf + i * 8), mem::Read32(hdr + inf + i * 8 + 4));
                    for (const auto& t : m.secs)
                        std::fprintf(stderr, "  pre-linked section %u home %08X size %08X\n", t.index, t.home, t.size);
                    std::abort();
                }
            }
        }

        // Reset home contents.
        for (const auto& s : m.secs)
        {
            if (s.flags & 2)
            {
                mem::MarkDirty(s.home, s.size);
                memset(mem::Host(s.home), 0, s.size);
            }
        }
        for (const auto& p : g_pristineModules)
        {
            for (const auto& s : m.secs)
            {
                if (p.addr == s.home)
                {
                    mem::MarkDirty(s.home, uint32_t(p.data.size()));
                    memcpy(mem::Host(s.home), p.data.data(), p.data.size());
                }
            }
        }

        // PM_WATCH_MODCODE=1 (debug): write-protect home code of modules from ID 40 on (fighters,
        // REX EX fighters) so the first runtime code patch faults with its writer's stack.
        static const bool watchCode = std::getenv("PM_WATCH_MODCODE") != nullptr;
        if (watchCode && id >= 40)
            for (const auto& s : m.secs)
                if ((s.flags & 1) && s.home >= mem::HOMES_BASE)
                    mem::Protect((s.home + 0xFFF) & ~0xFFFu, ((s.home + s.size) & ~0xFFFu) - ((s.home + 0xFFF) & ~0xFFFu), false);

        // Header: absolute section table pointing at homes.
        uint32_t info = mem::Read32(hdr + H_SECTION_INFO);
        if (info < 0x80000000)
        {
            // Remember where each section sits in the heap copy (Gecko codes target console addresses).
            auto& hm = heapMaps[hdr];
            hm.clear();
            for (const auto& s : m.secs)
            {
                uint32_t off = mem::Read32(hdr + info + s.index * 8) & ~1u;
                if (off && !(s.flags & 2))
                    hm.push_back({ hdr + off, s.size, s.home, (s.flags & 1) != 0 });
            }
            info += hdr;
            mem::Write32(hdr + H_SECTION_INFO, info);
        }
        for (const auto& s : m.secs)
            mem::Write32(info + s.index * 8, s.home | ((s.flags & 1) ? 1 : 0));
        mem::Write32(hdr + H_PROLOG, m.prolog);
        mem::Write32(hdr + H_EPILOG, m.epilog);
        mem::Write32(hdr + H_UNRESOLVED, m.unresolved);

        // Append to the module list.
        uint32_t tail = mem::Read32(MODULE_LIST_TAIL);
        mem::Write32(hdr + H_NEXT, 0);
        mem::Write32(hdr + H_PREV, tail);
        if (tail) mem::Write32(tail + H_NEXT, hdr);
        else mem::Write32(MODULE_LIST_HEAD, hdr);
        mem::Write32(MODULE_LIST_TAIL, hdr);
        std::printf("OSLink: module %u at home (header %08X, bss %08X, prolog %08X)\n", id, hdr, bss, m.prolog);
        return true;
    }
}

// Rollback set (net/rollback.cpp): every non-code section home of every pre-linked module (.data/.bss etc).
void ForEachRelDataSection(void (*fn)(uint32_t home, uint32_t size))
{
    if (modules.empty())
        LoadLayout();
    for (const auto& [id, variants] : modules)
        for (const Module& m : variants)
            for (const Sec& s : m.secs)
                if (!(s.flags & 1) && s.size)
                    fn(s.home, s.size);
}

bool ModuleHeapToHome(uint32_t addr, uint32_t& home, bool& exec)
{
    for (const auto& [hdr, secs] : heapMaps)
        for (const auto& s : secs)
            if (addr - s.heap < s.size)
            {
                home = s.home + (addr - s.heap);
                exec = s.exec;
                return true;
            }
    return false;
}

// OSLink(OSModuleHeader* module, void* bss) / OSLinkFixed(module, bss)
HLE(OSLink) { ctx.r3.u64 = Link(ctx.r3.u32, ctx.r4.u32) ? 1 : 0; }
HLE(OSLinkFixed) { ctx.r3.u64 = Link(ctx.r3.u32, ctx.r4.u32) ? 1 : 0; }

// OSUnlink(OSModuleHeader* module): remove from the module list.
HLE(OSUnlink)
{
    uint32_t hdr = ctx.r3.u32;
    heapMaps.erase(hdr);
    uint32_t next = mem::Read32(hdr + H_NEXT), prev = mem::Read32(hdr + H_PREV);
    if (next) mem::Write32(next + H_PREV, prev);
    else mem::Write32(MODULE_LIST_TAIL, prev);
    if (prev) mem::Write32(prev + H_NEXT, next);
    else mem::Write32(MODULE_LIST_HEAD, next);
    ctx.r3.u64 = 1;
}
