// Diagnostics for the THP movie player (Brawl's copy of the SDK THPPlayer; ActivePlayer 0x8049DC00).
#include <cstdio>
#include "ppc_recomp_shared.h"
#include "../memory.h"

extern "C" PPC_FUNC(__imp__sub_8007C61C);

// fn_8007C61C = THPPlayerPrepare(frameNum, playFlag, audioTrack)
PPC_FUNC(sub_8007C61C)
{
    constexpr uint32_t P = 0x8049DC00;
    uint32_t a = ctx.r3.u32, b = ctx.r4.u32, c = ctx.r5.u32;
    std::printf("[thp] prepare(%d, %u, %d): open=%u state=%u audioExist=%u nAudio=%u nFrames=%u\n", int32_t(a), b, int32_t(c),
        mem::Read32(P + 160), mem::Host(P + 164)[0], mem::Host(P + 167)[0], mem::Read32(P + 152), mem::Read32(P + 80));
    __imp__sub_8007C61C(ctx, base);
    std::printf("[thp] prepare -> %d\n", ctx.r3.s32);
}

#include "brawl_symbols.h"
HLE_DECLARE_ORIG(THPVideoDecode);
HLE(THPVideoDecode)
{
    HLE_ORIG(THPVideoDecode)(ctx, base);
    static int n = 0;
    if (n++ < 5 || ctx.r3.s32 != 0)
    {
        std::printf("[thp] THPVideoDecode -> %d\n", ctx.r3.s32);
        std::fflush(stdout);
    }
}
