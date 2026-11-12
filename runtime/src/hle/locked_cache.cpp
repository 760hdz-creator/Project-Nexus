// Locked cache (16 KB scratchpad at 0xE0000000) and its DMA engine, used by the THP video decoder.
// Mapped as RAM (memory.cpp); DMA transfers become memcpy and complete immediately.
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../memory.h"

namespace
{
    uint32_t Blocks(uint32_t n) { return (n == 0 ? 128 : n) * 32; }
}

// HID2: LCE (0x10000000) is what THPVideoDecode checks before using the locked cache.
static uint32_t g_hid2 = 0;
constexpr uint32_t HID2_LCE = 0x10000000;
HLE(PPCMfhid2) { ctx.r3.u64 = g_hid2; }
HLE(PPCMthid2) { g_hid2 = ctx.r3.u32; }
HLE(LCEnable) { memset(mem::Host(mem::LOCKED_CACHE), 0, 0x4000); g_hid2 |= HID2_LCE; }
HLE(LCDisable) { g_hid2 &= ~HID2_LCE; }
// LCLoadBlocks(void* destTag, void* srcAddr, u32 numBlocks): RAM -> locked cache
HLE(LCLoadBlocks) { mem::MarkDirty(ctx.r3.u32, Blocks(ctx.r5.u32 & 0x7F)); memmove(mem::Host(ctx.r3.u32), mem::Host(ctx.r4.u32), Blocks(ctx.r5.u32 & 0x7F)); }
// LCStoreBlocks(void* destAddr, void* srcTag, u32 numBlocks): locked cache -> RAM
HLE(LCStoreBlocks) { mem::MarkDirty(ctx.r3.u32, Blocks(ctx.r5.u32 & 0x7F)); memmove(mem::Host(ctx.r3.u32), mem::Host(ctx.r4.u32), Blocks(ctx.r5.u32 & 0x7F)); }
// LCLoadData / LCStoreData(dest, src, nBytes): returns the number of DMA transactions
HLE(LCLoadData) { uint32_t n = (ctx.r5.u32 + 31) & ~31u; mem::MarkDirty(ctx.r3.u32, n); memmove(mem::Host(ctx.r3.u32), mem::Host(ctx.r4.u32), n); ctx.r3.u64 = (n + 4095) / 4096; }
HLE(LCStoreData) { uint32_t n = (ctx.r5.u32 + 31) & ~31u; mem::MarkDirty(ctx.r3.u32, n); memmove(mem::Host(ctx.r3.u32), mem::Host(ctx.r4.u32), n); ctx.r3.u64 = (n + 4095) / 4096; }
HLE(LCQueueLength) { ctx.r3.u64 = 0; }
HLE(LCQueueWait) {}
