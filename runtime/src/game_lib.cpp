#include "game_lib.h"
#include <cstdio>
#include <set>
#include <string>
#include "game_abi.h"
#include "hooks.h"
#include "memory.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

extern "C" uint64_t PpcGuestTimebase(); // timebase.cpp
extern "C" uint8_t (*g_ppcDirtyPagesPtr)[0x40000] = nullptr; // Load() points it into the game library

namespace
{
    const PmGameApi* g_api = nullptr;

    PPCFunc* FindHook(uint32_t addr)
    {
        for (hooks::Reg* r = hooks::Reg::first; r; r = r->next)
            if (r->addr == addr)
                return r->fn;
        return nullptr;
    }

    bool Fail(const std::string& what)
    {
        std::fprintf(stderr, "*** game library: %s. Press SET UP (or UPDATE GAME) in the launcher to build it again.\n", what.c_str());
        return false;
    }
}

bool game::Load(const std::filesystem::path& dir)
{
#ifdef _WIN32
    const auto path = dir / "game.dll";
    HMODULE m = LoadLibraryW(path.c_str());
    if (!m)
        return Fail("cannot load game.dll (error " + std::to_string(GetLastError()) + ")");
    auto init = reinterpret_cast<PmGameInitFn>(reinterpret_cast<void*>(GetProcAddress(m, "PmGameInit")));
#else
    const auto path = dir / "game.so";
    void* m = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!m)
        return Fail(std::string("cannot load game.so: ") + dlerror());
    auto init = reinterpret_cast<PmGameInitFn>(dlsym(m, "PmGameInit"));
#endif
    if (!init)
        return Fail("no PmGameInit in it");
    static const PmHostApi host{ PpcWgpipeWrite8, PpcWgpipeWrite16, PpcWgpipeWrite32, PpcLrMismatch, PpcToggleMiss,
                                 PpcGuestTimebase, FindHook };
    const PmGameApi* api = init(&host);
    if (api->abi != PM_GAME_ABI || api->ctxSize != sizeof(PPCContext) || api->ctxOffsets != PmCtxOffsets())
        return Fail("built for another version");
    if (api->codeBase != PPC_CODE_BASE || api->codeSize != PPC_CODE_SIZE || api->imageSize != PPC_IMAGE_SIZE)
        return Fail("built for another game");
    // Every runtime hook must be compiled in (a direct call inside the game library would miss it) and vice versa.
    std::set<uint32_t> regs;
    for (hooks::Reg* r = hooks::Reg::first; r; r = r->next)
        if (!regs.insert(r->addr).second)
            return Fail("two hooks on one function");
    if (api->hookMissing || api->hookCount != regs.size())
        return Fail("hook list differs (" + std::to_string(api->hookCount) + " built, " + std::to_string(api->hookMissing) +
                    " missing, runtime has " + std::to_string(regs.size()) + ")");
    for (hooks::Orig* o = hooks::Orig::first; o; o = o->next)
    {
        for (const PPCFuncMapping* p = api->origs; p->host; p++)
            if (p->guest == o->addr)
                o->fn = p->host;
        if (!o->fn)
            return Fail("original body missing");
    }
    g_ppcDirtyPagesPtr = api->dirtyPages;
    g_api = api;
    return true;
}

size_t game::FillFunctionTable()
{
    size_t n = 0;
    for (const PPCFuncMapping* p = g_api->map; p->host; p++, n++)
        PPC_LOOKUP_FUNC(mem::base, p->guest) = p->host;
    // Hooked slots jump straight to the runtime (the mapped host there is the library's forwarder).
    for (const PPCFuncMapping* p = g_api->map; p->host; p++)
        if (PPCFunc* h = FindHook(uint32_t(p->guest)))
            PPC_LOOKUP_FUNC(mem::base, p->guest) = h;
    return n;
}

PPCFunc* game::Start() { return g_api->start; }

void game::ListHooks()
{
    std::set<uint32_t> h, o;
    for (hooks::Reg* r = hooks::Reg::first; r; r = r->next)
        h.insert(r->addr);
    for (hooks::Orig* r = hooks::Orig::first; r; r = r->next)
        o.insert(r->addr);
    for (uint32_t a : h)
        std::printf("H %08X\n", a);
    for (uint32_t a : o)
        std::printf("O %08X\n", a);
}
