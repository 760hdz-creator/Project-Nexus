// Debug: PM_SCENE_JUMP=<from>[#<n>]:<to> turns the n-th (default first) gfSceneManager::setNextScene(<from>)
// into setNextScene(<to>), to reach a late scene fast (for example scIntro:scEnding after a Classic pick).
// <to> must be a registered scene: its name pointer comes from the manager's own list.
// REX build only (regress rex_ending_ex), so the other games' hook lists stay the same.
#ifdef PM_REX
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../memory.h"

namespace
{
    std::string jumpFrom, jumpTo;
    uint32_t jumpVisit = 1, seen = 0;
    bool parsed = false, done = false;

    void Parse()
    {
        parsed = true;
        const char* env = std::getenv("PM_SCENE_JUMP");
        if (!env)
            return;
        std::string s = env;
        size_t colon = s.find(':');
        if (colon == std::string::npos)
            return;
        jumpFrom = s.substr(0, colon);
        jumpTo = s.substr(colon + 1);
        size_t hash = jumpFrom.find('#');
        if (hash != std::string::npos)
        {
            jumpVisit = uint32_t(std::strtoul(jumpFrom.c_str() + hash + 1, nullptr, 10));
            jumpFrom.resize(hash);
        }
    }
}

HLE_DECLARE_ORIG(setNextScene__14gfSceneManagerFv);

// setNextScene(this, const char* name, int): scenes at this+24, count at this+624, a scene's name pointer at +0.
HLE(setNextScene__14gfSceneManagerFv)
{
    if (!parsed)
        Parse();
    if (!done && !jumpFrom.empty() && ctx.r4.u32 && jumpFrom == (const char*)mem::Host(ctx.r4.u32) && ++seen == jumpVisit)
    {
        done = true;
        uint32_t mgr = ctx.r3.u32, count = mem::Read32(mgr + 624);
        for (uint32_t i = 0; i < count; ++i)
        {
            uint32_t scene = mem::Read32(mgr + 24 + i * 4);
            uint32_t name = scene ? mem::Read32(scene) : 0;
            if (name && jumpTo == (const char*)mem::Host(name))
            {
                std::printf("[scene] jump: %s -> %s\n", jumpFrom.c_str(), jumpTo.c_str());
                // PM_SCENE_JUMP_ARG=<n>: the scene argument (stored at manager +640; scEnding reads the
                // fighter's cosmetic slot id from its low half, e.g. 0xC7 = REX Sol).
                if (const char* s = std::getenv("PM_SCENE_JUMP_ARG"))
                {
                    ctx.r5.u64 = uint32_t(std::strtoul(s, nullptr, 0));
                    std::printf("[scene] argument %08X\n", ctx.r5.u32);
                }
                ctx.r4.u64 = name;
                break;
            }
        }
        if (ctx.r4.u32 && jumpTo != (const char*)mem::Host(ctx.r4.u32))
            std::printf("[scene] jump: %s not registered\n", jumpTo.c_str());
    }
    HLE_ORIG(setNextScene__14gfSceneManagerFv)(ctx, base);
}
#endif
