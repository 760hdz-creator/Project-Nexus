// REL modules are pre-linked (tools/prelink.py): code and data live at fixed "home" addresses and
// the recompiled code references those. The game still loads each .rel into a heap and calls
// OSLink on it; here the module is (re)activated at its home instead:
//   - home .data/.rodata/etc reset from the pristine pre-linked image, .bss zeroed
//   - the header's section table / prolog / epilog / unresolved point at the homes
//   - the header joins the OS module list (OS_MODULE_LIST 0x800030C8/0x800030CC)
// No relocation happens at runtime; the heap copy of the module is never executed.
#include <cstdio>
#include <fstream>
#include <map>
#include <vector>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../loader.h"
#include "../memory.h"

namespace fs = std::filesystem;
extern fs::path g_root;

namespace
{
    struct Sec { uint32_t index, home, size, flags; };
    struct Module { uint32_t prolog, epilog, unresolved; std::vector<Sec> secs; };
    std::map<uint32_t, Module> modules;

    constexpr uint32_t MODULE_LIST_HEAD = 0x800030C8, MODULE_LIST_TAIL = 0x800030CC;
    // OSModuleHeader
    constexpr uint32_t H_ID = 0x0, H_NEXT = 0x4, H_PREV = 0x8, H_NUM_SECTIONS = 0xC, H_SECTION_INFO = 0x10;
    constexpr uint32_t H_PROLOG = 0x34, H_EPILOG = 0x38, H_UNRESOLVED = 0x3C;

    uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

    void LoadLayout()
    {
        std::ifstream in(g_root / "assets" / "brawl.layout.bin", std::ios::binary);
        std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (d.size() < 4)
        {
            std::fprintf(stderr, "os_module: missing assets/brawl.layout.bin (run tools/prelink.py)\n");
            return;
        }
        const uint8_t* p = d.data();
        uint32_t count = Be32(p); p += 4;
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t id = Be32(p), prolog = Be32(p + 4), epilog = Be32(p + 8), unres = Be32(p + 12), n = Be32(p + 16);
            p += 20;
            Module m{ prolog, epilog, unres, {} };
            for (uint32_t s = 0; s < n; s++, p += 16)
                m.secs.push_back({ Be32(p), Be32(p + 4), Be32(p + 8), Be32(p + 12) });
            modules[id] = std::move(m);
        }
    }

    bool Link(uint32_t hdr)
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
        const Module& m = it->second;

        // Reset home contents.
        for (const auto& s : m.secs)
        {
            if (s.flags & 2)
                memset(mem::Host(s.home), 0, s.size);
        }
        for (const auto& p : g_pristineModules)
        {
            for (const auto& s : m.secs)
            {
                if (p.addr == s.home)
                    memcpy(mem::Host(s.home), p.data.data(), p.data.size());
            }
        }

        // Header: absolute section table pointing at homes.
        uint32_t info = mem::Read32(hdr + H_SECTION_INFO);
        if (info < 0x80000000)
        {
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
        std::printf("OSLink: module %u at home (header %08X, prolog %08X)\n", id, hdr, m.prolog);
        return true;
    }
}

// OSLink(OSModuleHeader* module, void* bss) / OSLinkFixed(module, bss)
HLE(OSLink) { ctx.r3.u64 = Link(ctx.r3.u32) ? 1 : 0; }
HLE(OSLinkFixed) { ctx.r3.u64 = Link(ctx.r3.u32) ? 1 : 0; }

// OSUnlink(OSModuleHeader* module): remove from the module list.
HLE(OSUnlink)
{
    uint32_t hdr = ctx.r3.u32;
    uint32_t next = mem::Read32(hdr + H_NEXT), prev = mem::Read32(hdr + H_PREV);
    if (next) mem::Write32(next + H_PREV, prev);
    else mem::Write32(MODULE_LIST_TAIL, prev);
    if (prev) mem::Write32(prev + H_NEXT, next);
    else mem::Write32(MODULE_LIST_HEAD, next);
    ctx.r3.u64 = 1;
}
