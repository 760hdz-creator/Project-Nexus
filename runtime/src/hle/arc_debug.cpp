// PM_ARC_LOG=1: gfArchive::getData lookups that return null (=2: every lookup) (type, index, id, caller), and
// muMenu::exchangeMuSelchkind2MuStockchkind results (CSS portrait index chain).
#include <cstdio>
#include <cstdlib>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"

namespace { const bool arcLog = std::getenv("PM_ARC_LOG") != nullptr; }

HLE_DECLARE_ORIG(getData__9gfArchiveF11ARCNodeTypeiUs);
HLE(getData__9gfArchiveF11ARCNodeTypeiUs)
{
    uint32_t arc = ctx.r3.u32, type = ctx.r4.u32, index = ctx.r5.u32, id = ctx.r6.u32;
    uint32_t lr = uint32_t(ctx.lr);
    HLE_ORIG(getData__9gfArchiveF11ARCNodeTypeiUs)(ctx, base);
    static const bool all = arcLog && std::atoi(std::getenv("PM_ARC_LOG")) >= 2; // 2: every lookup
    if (arcLog && ctx.r3.u32 == 0)
        std::printf("[arc] getData(arc %08X, type %u, index %d, id %04X) = null, lr %08X\n", arc, type, int32_t(index), id & 0xFFFF, lr);
    else if (all)
        std::printf("[arc] getData(arc %08X, type %u, index %d, id %04X) = %08X, lr %08X\n", arc, type, int32_t(index), id & 0xFFFF, ctx.r3.u32, lr);
}

HLE_DECLARE_ORIG(exchangeMuSelchkind2MuStockchkind__6muMenuFi);
HLE(exchangeMuSelchkind2MuStockchkind__6muMenuFi)
{
    int32_t in = ctx.r3.s32;
    uint32_t lr = uint32_t(ctx.lr);
    HLE_ORIG(exchangeMuSelchkind2MuStockchkind__6muMenuFi)(ctx, base);
    if (arcLog)
        std::printf("[arc] selchkind %d -> stockchkind %d, lr %08X\n", in, ctx.r3.s32, lr);
}

HLE_DECLARE_ORIG(CXUncompressLZ);
HLE(CXUncompressLZ)
{
    uint32_t src = ctx.r3.u32, dst = ctx.r4.u32, lr = uint32_t(ctx.lr);
    if (arcLog)
    {
        uint32_t hdr = PPC_LOAD_U32(src);
        uint32_t size = ((hdr & 0xFF) << 16) | (hdr & 0xFF00) | ((hdr >> 16) & 0xFF);
        std::printf("[arc] CXUncompressLZ(%08X type %02X -> %08X, %X bytes), lr %08X\n", src, hdr >> 24, dst, size, lr);
    }
    HLE_ORIG(CXUncompressLZ)(ctx, base);
}

// PM_HEAP_LOG=<lo>-<hi> (hex): MEM expanded-heap allocs/frees whose block lies in that range,
// with size, alignment and caller (allocation order / free holes behind heap overlaps).
namespace
{
    uint32_t heapLo = 0, heapHi = 0;
    const bool heapLog = [] {
        const char* e = std::getenv("PM_HEAP_LOG");
        return e && std::sscanf(e, "%x-%x", &heapLo, &heapHi) == 2;
    }();
}

HLE_DECLARE_ORIG(alloc__12gfMemoryPoolFPvUli);
HLE(alloc__12gfMemoryPoolFPvUli)
{
    uint32_t pool = ctx.r3.u32, size = ctx.r4.u32, lr = uint32_t(ctx.lr);
    int32_t align = ctx.r5.s32;
    HLE_ORIG(alloc__12gfMemoryPoolFPvUli)(ctx, base);
    if (heapLog && ctx.r3.u32 >= heapLo && ctx.r3.u32 < heapHi)
        std::printf("[heap] alloc pool %08X size %X align %d -> %08X..%08X lr %08X\n", pool, size, align,
            ctx.r3.u32, ctx.r3.u32 + size, lr);
}

HLE_DECLARE_ORIG(free__FPv);
HLE(free__FPv)
{
    uint32_t p = ctx.r3.u32;
    if (heapLog && p >= heapLo && p < heapHi)
        std::printf("[heap] free %08X lr %08X\n", p, uint32_t(ctx.lr));
    HLE_ORIG(free__FPv)(ctx, base);
}



// PM_TASK_CHECK=1: gfTask::process returning with a callee-saved register (r14-r31) or r1 changed
// (a recompiled path left a function without its epilogue). Logs the task and the lr it left.
HLE_DECLARE_ORIG(process__6gfTaskFQ26gfTask11ProcessType);
HLE(process__6gfTaskFQ26gfTask11ProcessType)
{
    static const bool check = std::getenv("PM_TASK_CHECK") != nullptr;
    if (!check)
        return HLE_ORIG(process__6gfTaskFQ26gfTask11ProcessType)(ctx, base);
    uint32_t saved[19], task = ctx.r3.u32, type = ctx.r4.u32;
    saved[18] = ctx.r1.u32;
    for (int i = 0; i < 18; i++)
        saved[i] = (&ctx.r14)[i].u32;
    HLE_ORIG(process__6gfTaskFQ26gfTask11ProcessType)(ctx, base);
    bool bad = ctx.r1.u32 != saved[18];
    for (int i = 0; i < 18; i++)
        bad |= (&ctx.r14)[i].u32 != saved[i];
    if (!bad)
        return;
    std::printf("[task] process(task %08X, type %u) changed:\n", task, type);
    for (int i = 0; i < 18; i++)
        if ((&ctx.r14)[i].u32 != saved[i])
            std::printf("  r%d %08X -> %08X\n", 14 + i, saved[i], (&ctx.r14)[i].u32);
    if (ctx.r1.u32 != saved[18])
        std::printf("  r1 %08X -> %08X\n", saved[18], ctx.r1.u32);
    std::printf("  lr %08X, task words %08X %08X %08X %08X\n", uint32_t(ctx.lr), PPC_LOAD_U32(task), PPC_LOAD_U32(task + 4), PPC_LOAD_U32(task + 8), PPC_LOAD_U32(task + 0x3C));
}


// PM_SCNMDL_LOG=1: ScnMdl construct (fn_801B0B40: allocator r3, ResMdl r5, ...) returning null: args,
// ResMdl name, caller (REX sweep: item model for Navarre 87 / Daisy 94 came back null -> write to +0x11C).
HLE_DECLARE_ORIG(fn_801B0B40);
HLE(fn_801B0B40)
{
    const PPCContext in = ctx;
    HLE_ORIG(fn_801B0B40)(ctx, base);
    static const bool log = std::getenv("PM_SCNMDL_LOG") != nullptr;
    if (log && ctx.r3.u32 == 0)
    {
        const uint32_t mdl = in.r5.u32 ? PPC_LOAD_U32(in.r5.u32) : 0;
        const uint32_t nameOfs = mdl ? PPC_LOAD_U32(mdl + 0x14) : 0;
        std::printf("[scnmdl] construct null: alloc %08X size* %08X resmdl %08X (%08X name@+14 %08X) r6 %08X r7 %08X r8 %08X lr %08X\n",
            in.r3.u32, in.r4.u32, in.r5.u32, mdl, nameOfs, in.r6.u32, in.r7.u32, in.r8.u32, uint32_t(in.lr));
        std::fflush(stdout);
    }
}
