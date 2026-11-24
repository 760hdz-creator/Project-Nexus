#pragma once
// Guest functions the runtime replaces (HLE / HOOK) and the original bodies it still calls (HLE_ORIG / ORIG).
// Both register by guest address; the game library resolves them at load (game_lib.cpp).
#include "ppc_recomp_shared.h"

namespace hooks
{
    struct Reg
    {
        uint32_t addr;
        PPCFunc* fn;
        Reg* next;
        static inline Reg* first = nullptr;
        Reg(uint32_t a, PPCFunc* f) : addr(a), fn(f), next(first) { first = this; }
    };
    struct Orig
    {
        uint32_t addr;
        PPCFunc* fn = nullptr; // set when the game library loads
        Orig* next;
        static inline Orig* first = nullptr;
        explicit Orig(uint32_t a) : addr(a), next(first) { first = this; }
        void operator()(PPCContext& ctx, uint8_t* base) const { fn(ctx, base); }
    };
}

#define HLE_PASTE_(a, b) a##b
#define HLE_PASTE(a, b) HLE_PASTE_(a, b)
#define PM_HOOK(addr, fn) PPC_FUNC(fn); static hooks::Reg HLE_PASTE(g_reg_, fn)(addr, fn); PPC_FUNC(fn)
// By address: HOOK(80212730) { ... } replaces the function; ORIG(80212730); declares orig_sub_80212730.
#define HOOK(a) PM_HOOK(0x##a##u, sub_##a)
#define ORIG(a) static hooks::Orig orig_sub_##a(0x##a##u)
// By decomp name (brawl_symbols.h): HLE(OSInit) { ... }
#define HLE(n) PM_HOOK(HLE_ADDR_##n, HLE_SUB_##n)
#define HLE_ADDR(n) HLE_ADDR_##n
// Original recompiled body of an HLE'd function: HLE_ORIG(OSCreateThread)(ctx, base);
#define HLE_ORIG(n) HLE_PASTE(orig_, HLE_SUB_##n)
// Declare at file scope before using HLE_ORIG(n).
#define HLE_DECLARE_ORIG(n) static hooks::Orig HLE_PASTE(orig_, HLE_SUB_##n)(HLE_ADDR_##n)
// A guest function by name through the function table (hooked or not): GUEST(OSYieldThread)(ctx, mem::base);
#define GUEST(n) (PPC_LOOKUP_FUNC(mem::base, HLE_ADDR_##n))
