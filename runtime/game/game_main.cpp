// Game library entry: compiled together with the recompiled code (generated*/) on the player's PC. game_hooks.inc is
// written by tools/nexus_build.py from records/hooks_<game>.txt: PM_H(addr) = a function the runtime replaces,
// PM_O(addr) = an original body the runtime calls.
#include "ppc_recomp_shared.h"
#include "../src/game_abi.h"

#ifdef _WIN32
#define PM_EXPORT extern "C" __declspec(dllexport)
#else
#define PM_EXPORT extern "C" __attribute__((visibility("default")))
#endif

extern "C" uint8_t g_ppcDirtyPages[0x40000] = {};

static PmHostApi g_host;
extern "C" void PpcWgpipeWrite8(uint8_t v) { g_host.wgpipe8(v); }
extern "C" void PpcWgpipeWrite16(uint16_t v) { g_host.wgpipe16(v); }
extern "C" void PpcWgpipeWrite32(uint32_t v) { g_host.wgpipe32(v); }
extern "C" void PpcLrMismatch(PPCContext& ctx, uint32_t site) { g_host.lrMismatch(ctx, site); }
extern "C" void PpcToggleMiss(uint32_t site, uint32_t word) { g_host.toggleMiss(site, word); }
extern "C" uint64_t PpcGuestTimebase() { return g_host.timebase(); }

// Direct calls inside the game library reach a hooked function here (strong symbol, beats the weak recompiled one).
#define PM_H(a) static PPCFunc* g_hook_##a; PPC_FUNC(sub_##a) { g_hook_##a(ctx, base); }
#define PM_O(a) extern "C" PPC_FUNC(__imp__sub_##a);
#include "game_hooks.inc"
#undef PM_H
#undef PM_O

PM_EXPORT const PmGameApi* PmGameInit(const PmHostApi* host)
{
    g_host = *host;
    static const PPCFuncMapping origs[] = {
#define PM_H(a)
#define PM_O(a) { 0x##a##u, __imp__sub_##a },
#include "game_hooks.inc"
#undef PM_H
#undef PM_O
        { 0, nullptr }
    };
    static PmGameApi api;
    api = { PM_GAME_ABI, uint32_t(sizeof(PPCContext)), PmCtxOffsets(), PPC_CODE_BASE, PPC_CODE_SIZE, PPC_IMAGE_SIZE,
            PPCFuncMappings, _xstart, &g_ppcDirtyPages, 0, 0, origs };
#define PM_H(a) api.hookCount++; if (!(g_hook_##a = host->hook(0x##a##u))) api.hookMissing++;
#define PM_O(a)
#include "game_hooks.inc"
#undef PM_H
#undef PM_O
    return &api;
}
