// OSReport / OSPanic / OSFatal: the game's debug text, formatted host-side.
#include <cstdio>
#include <string>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "guest_printf.h"
#include "../memory.h"

// MWCC varargs: integer/pointer args continue in r(first..10), doubles in f1..f8, then the stack
// (not needed by the SDK's report calls; logged as "<stack arg>").
std::string GuestFormat(PPCContext& ctx, uint32_t fmtAddr, int firstGpr)
{
    const PPCRegister* gprs[] = { &ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10 };
    const PPCRegister* fprs[] = { &ctx.f1, &ctx.f2, &ctx.f3, &ctx.f4, &ctx.f5, &ctx.f6, &ctx.f7, &ctx.f8 };
    int gi = firstGpr - 3, fi = 0;
    auto nextInt = [&]() -> uint32_t { return gi < 8 ? gprs[gi++]->u32 : 0; };
    auto nextDouble = [&]() -> double { return fi < 8 ? fprs[fi++]->f64 : 0.0; };

    std::string out;
    const char* f = (const char*)mem::Host(fmtAddr);
    char spec[32];
    char buf[512];
    while (*f)
    {
        if (*f != '%')
        {
            out += *f++;
            continue;
        }
        int n = 0;
        spec[n++] = *f++;
        while (*f && strchr("-+ #0123456789.lhzjt", *f) && n < 30)
            spec[n++] = *f++;
        char conv = *f ? *f++ : 0;
        spec[n++] = conv;
        spec[n] = 0;
        // drop length modifiers; guest ints are 32-bit (ll would take two regs, rare in SDK reports)
        std::string s(spec);
        for (char m : { 'l', 'h', 'z', 'j', 't' })
            s.erase(std::remove(s.begin(), s.end(), m), s.end());
        switch (conv)
        {
        case 'd': case 'i': snprintf(buf, sizeof(buf), s.c_str(), int32_t(nextInt())); out += buf; break;
        case 'u': case 'x': case 'X': case 'o': case 'c': snprintf(buf, sizeof(buf), s.c_str(), nextInt()); out += buf; break;
        case 'p': snprintf(buf, sizeof(buf), "0x%08X", nextInt()); out += buf; break;
        case 's': { uint32_t a = nextInt(); snprintf(buf, sizeof(buf), s.c_str(), a ? (const char*)mem::Host(a) : "(null)"); out += buf; break; }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': snprintf(buf, sizeof(buf), s.c_str(), nextDouble()); out += buf; break;
        case '%': out += '%'; break;
        default: out += spec; break;
        }
    }
    return out;
}

void PmPadScene(const std::string& scene); // pad.cpp: scene-relative input script

HLE(OSReport)
{
    std::string s = GuestFormat(ctx, ctx.r3.u32, 4);
    std::fputs(s.c_str(), stdout);
    std::fflush(stdout);
    // gfSceneManager logs "scFrom -> scTo" (menu scenes are mu*, e.g. muMenuMain)
    size_t arrow = s.find(" -> sc");
    if (arrow == std::string::npos)
        arrow = s.find(" -> mu");
    if (arrow != std::string::npos)
    {
        std::string to = s.substr(arrow + 4);
        to.erase(to.find_last_not_of(" \r\n") + 1);
        PmPadScene(to);
    }
}

HLE(OSPanic)
{
    // OSPanic(const char* file, int line, const char* fmt, ...)
    std::fprintf(stderr, "OSPanic %s:%d: %s\n", (const char*)mem::Host(ctx.r3.u32), ctx.r4.s32, GuestFormat(ctx, ctx.r5.u32, 6).c_str());
    std::fflush(stderr);
    std::abort();
}

HLE(OSFatal)
{
    // OSFatal(GXColor fg, GXColor bg, const char* msg)
    std::fprintf(stderr, "OSFatal: %s\n", (const char*)mem::Host(ctx.r5.u32));
    std::fflush(stderr);
    std::abort();
}
