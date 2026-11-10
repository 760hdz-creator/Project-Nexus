// PM_ARC_LOG=1: gfArchive::getData lookups that return null (type, index, id, caller), and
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
    if (arcLog && ctx.r3.u32 == 0)
        std::printf("[arc] getData(arc %08X, type %u, index %d, id %04X) = null, lr %08X\n", arc, type, int32_t(index), id & 0xFFFF, lr);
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
