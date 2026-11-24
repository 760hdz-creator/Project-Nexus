#pragma once
// The runtime (projectm, prebuilt, ships) and the recompiled game code (game.dll / game.so, built on the player's
// PC by tools/nexus_build.py from their own disc) meet here and nowhere else. docs/design_split.md.
// Include after ppc_recomp_shared.h.
#include <cstddef>
#include <cstdint>

constexpr uint32_t PM_GAME_ABI = 1; // bump when a struct below, PPCContext's use or a Ppc* host function changes

// Runtime functions the recompiled code calls (ppc_context.h).
struct PmHostApi
{
    void (*wgpipe8)(uint8_t);
    void (*wgpipe16)(uint16_t);
    void (*wgpipe32)(uint32_t);
    void (*lrMismatch)(PPCContext&, uint32_t);
    void (*toggleMiss)(uint32_t, uint32_t);
    uint64_t (*timebase)();
    PPCFunc* (*hook)(uint32_t guest); // the runtime's replacement of a guest function, null = none
};

struct PmGameApi
{
    uint32_t abi, ctxSize, ctxOffsets; // ctxOffsets = PmCtxOffsets(): both sides see the same PPCContext layout
    uint64_t codeBase, codeSize, imageSize;
    const PPCFuncMapping* map;      // guest address -> host function, {0, nullptr} ends it
    PPCFunc* start;                 // __start
    uint8_t (*dirtyPages)[0x40000]; // lives in the game library: every guest store writes it
    uint32_t hookCount;             // hooks compiled in (records/hooks_<game>.txt) ...
    uint32_t hookMissing;           // ... and how many of them the runtime did not provide
    const PPCFuncMapping* origs;    // original bodies behind hooks (HLE_ORIG), {0, nullptr} ends it
};

using PmGameInitFn = const PmGameApi* (*)(const PmHostApi*);

constexpr uint32_t PmCtxOffsets()
{
    return uint32_t(offsetof(PPCContext, r31) * 31 + offsetof(PPCContext, f31) * 37 + offsetof(PPCContext, fpscr) * 41 +
                    offsetof(PPCContext, ps1) * 43 + offsetof(PPCContext, gqr) * 47 + offsetof(PPCContext, cr7) * 53);
}
