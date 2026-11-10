// Project+ compatibility fixes for behaviour that differs from console under the recompile.
//
// AsyncRSP (Syringe plugin, CSS portraits) double-buffers portraits: slot 0 is sel_char's own
// portrait buffer, alloc(43, 0x40000) at 80693B1C; slot 1 is its own alloc of 0xE0000. Every
// load is memcpy'd into the current slot with the fixed size 0xE0000 (82DD12EC), and portrait
// files reach 0x4D980. Here the CSS archive (sc_selcharacter, requested first with all free
// space of the pool, which allocates top-down) sits right above slot 0, so the copy wiped its
// first 0xA0000 bytes (card models) -> GetResMat on 0xCC fill crashed at P1 activation.
// Slot 0 gets AsyncRSP's size. sel_char allocates one buffer per player (4 calls); 4 x 0xE0000
// does not fit in MenuResource (43) beside the archive (players 2-4 got NULL -> CXUncompressLZ
// to 0 when a second slot showed a portrait, e.g. Training's CPU), so they come from
// Fighter1Resoruce (18, 5.33 MB, empty in menus; freed by address on CSS exit). CSS exit reports
// each buffer "Already free" (also with the 0x40000 heap-43 buffers): sel_char and AsyncRSP both
// free it; gfPoolFree only reports.
#ifdef PM_PPLUS
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"

HLE_DECLARE_ORIG(alloc__13gfHeapManagerFQ25Heaps8HeapTypeUll);
HLE(alloc__13gfHeapManagerFQ25Heaps8HeapTypeUll)
{
    if (uint32_t(ctx.lr) == 0x80693B20 && ctx.r3.u32 == 43 && ctx.r4.u32 == 0x40000)
    {
        ctx.r3.u64 = 18;
        ctx.r4.u64 = 0xE0000;
    }
    HLE_ORIG(alloc__13gfHeapManagerFQ25Heaps8HeapTypeUll)(ctx, base);
}
#endif
