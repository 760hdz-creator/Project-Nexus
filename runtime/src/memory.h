#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

extern "C" uint8_t (*g_ppcDirtyPagesPtr)[0x40000]; // game_lib.cpp; the map lives in the game library (ppc_context.h PPC_DIRTY)
#undef g_ppcDirtyPages
#define g_ppcDirtyPages (*g_ppcDirtyPagesPtr)

// Guest address space (docs/design_runtime.md). One 4 GB reservation; MEM1/MEM2 have uncached mirrors.
namespace mem
{
    constexpr uint32_t MEM1_BASE = 0x80000000, MEM1_SIZE = 0x01800000, MEM1_MIRROR = 0xC0000000;
    constexpr uint32_t MEM2_BASE = 0x90000000, MEM2_SIZE = 0x04000000, MEM2_MIRROR = 0xD0000000;
    constexpr uint32_t HOMES_BASE = 0x82000000, HOMES_SIZE = 0x02000000; // pre-linked REL modules (P+ build: ~20 MB)
    constexpr uint32_t FUNC_TABLE_BASE = 0xA0000000;                       // PPC_FUNC_TABLE_BASE
    constexpr uint32_t LOCKED_CACHE = 0xE0000000, LOCKED_CACHE_SIZE = 0x10000;
    // Runtime-owned guest scratch (retrace queue, exception context, SD handles, irq stack), outside
    // the module homes (REX fills them to ~0x83F0E000).
    constexpr uint32_t SCRATCH_BASE = 0x84000000, SCRATCH_SIZE = 0x00100000;

    extern uint8_t* base;

    // Guest 0x00000000-0x017FFFFF (a MEM1 pointer without its 0x80000000 bit): no access until read. The first read
    // of a page logs and turns it into a read-only zero page, as Dolphin's non-MMU mode reads 0 there (REX data reads
    // one in acCmdInterpreter::systemCmdFuncCall, forge #15). Writes still crash. PM_LOW_READ_FAULT=1: crash on reads.
    constexpr uint32_t LOW_ZERO_SIZE = 0x01800000;
    // Fault handler side: true when hostAddr is a read in that range and the page is readable now (retry the access).
    bool LowZeroRead(uintptr_t hostAddr);

    bool Init(uint32_t funcTableSize);
    bool Protect(uint32_t guest, uint32_t size, bool writable); // page granular (debug watches)

    inline uint8_t* Host(uint32_t guest) { return base + guest; }

    inline uint32_t Read32(uint32_t a) { uint32_t v; memcpy(&v, base + a, 4); return __builtin_bswap32(v); }
    inline uint16_t Read16(uint32_t a) { uint16_t v; memcpy(&v, base + a, 2); return __builtin_bswap16(v); }
    // Host-side writes into guest RAM mark the rollback dirty map like guest stores do.
    inline void MarkDirty(uint32_t a, uint32_t n)
    {
        if (!n)
            return;
        for (uint32_t p = (a & 0x3FFFFFFFu) >> 12, last = ((a + n - 1) & 0x3FFFFFFFu) >> 12; p <= last; ++p)
            g_ppcDirtyPages[p] = 1;
    }
    inline void Write32(uint32_t a, uint32_t v) { MarkDirty(a, 4); v = __builtin_bswap32(v); memcpy(base + a, &v, 4); }
    inline void Write16(uint32_t a, uint16_t v) { MarkDirty(a, 2); v = __builtin_bswap16(v); memcpy(base + a, &v, 2); }
}
