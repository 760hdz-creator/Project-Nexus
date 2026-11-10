// PM_MEMSET_TRACE=<guest hex>: log every memset(dst, c, n) whose range covers that address,
// with the caller (lr). Diagnostics for heap fills (P+ hooks expect some memory to stay zero).
#include <cstdio>
#include <cstdlib>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"

HLE_DECLARE_ORIG(memset);
HLE(memset)
{
    static const uint32_t watch = [] {
        const char* e = std::getenv("PM_MEMSET_TRACE");
        return e ? uint32_t(std::strtoul(e, nullptr, 16)) : 0u;
    }();
    if (watch && watch - ctx.r3.u32 < ctx.r5.u32)
        std::printf("[memset] %08X fill %02X size %X from lr %08X\n", ctx.r3.u32, ctx.r4.u32 & 0xFF, ctx.r5.u32, uint32_t(ctx.lr));
    HLE_ORIG(memset)(ctx, base);
}

// Same watch for memcpy(dst, src, n) (a copy can smear heap fill over live data too).
HLE_DECLARE_ORIG(memcpy);
HLE(memcpy)
{
    static const uint32_t watch = [] {
        const char* e = std::getenv("PM_MEMSET_TRACE");
        return e ? uint32_t(std::strtoul(e, nullptr, 16)) : 0u;
    }();
    if (watch && watch - ctx.r3.u32 < ctx.r5.u32)
        std::printf("[memcpy] %08X <- %08X size %X from lr %08X\n", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, uint32_t(ctx.lr));
    HLE_ORIG(memcpy)(ctx, base);
}
