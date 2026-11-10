// PM_ARENA_LOG=1: trace MEM1/MEM2 arena changes with the guest caller (lr).
#include <cstdio>
#include <cstdlib>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"

static bool logArena = std::getenv("PM_ARENA_LOG") != nullptr;

#define TRACE_ARENA(name)                                                                        \
    HLE_DECLARE_ORIG(name);                                                                      \
    HLE(name)                                                                                    \
    {                                                                                            \
        uint32_t a = ctx.r3.u32, b = ctx.r4.u32, lr = uint32_t(ctx.lr);                          \
        HLE_ORIG(name)(ctx, base);                                                               \
        if (logArena)                                                                            \
            std::printf("[arena] %s(%08X, %08X) -> %08X from %08X\n", #name, a, b, ctx.r3.u32, lr); \
    }

TRACE_ARENA(OSSetMEM2ArenaLo)
TRACE_ARENA(OSSetMEM2ArenaHi)
TRACE_ARENA(OSAllocFromMEM2ArenaLo)
TRACE_ARENA(OSSetMEM1ArenaLo)
TRACE_ARENA(OSAllocFromMEM1ArenaLo)
