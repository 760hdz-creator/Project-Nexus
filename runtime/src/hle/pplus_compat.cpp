// Project+ compatibility fixes for behaviour that differs from console under the recompile.
//
// AsyncRSP (Syringe plugin, CSS portraits) double-buffers portraits: slot 0 is sel_char's own
// portrait buffer, alloc(43, 0x40000) at 80693B1C; slot 1 is its own alloc of 0xE0000. Every
// load is memcpy'd into the current slot with the fixed size 0xE0000 (82DD12EC), and portrait
// files reach 0x4D980. Here the CSS archive (sc_selcharacter, requested first with all free
// space of the pool, which allocates top-down) sits right above slot 0, so the copy wiped its
// first 0xA0000 bytes (card models) -> GetResMat on 0xCC fill crashed at P1 activation.
// Slot 0 gets AsyncRSP's size. sel_char allocates one buffer per player (4 calls); 4 x 0xE0000
// does not fit in MenuResource (43) beside the archive (players 2-4 got NULL -> CXUncompressLZ
// to 0 when a second slot showed a portrait, e.g. Training's CPU), so they come from
// Fighter1Resoruce (18, 5.33 MB, empty in menus; freed by address on CSS exit). CSS exit reports
// each buffer "Already free" (also with the 0x40000 heap-43 buffers): sel_char and AsyncRSP both
// free it; gfPoolFree only reports.
#ifdef PM_PPLUS
#include "ppc_recomp_shared.h"
#include "hooks.h"
#include "brawl_symbols.h"
#include "../memory.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include "../mod_paths.h"

HLE_DECLARE_ORIG(alloc__13gfHeapManagerFQ25Heaps8HeapTypeUll);
HLE(alloc__13gfHeapManagerFQ25Heaps8HeapTypeUll)
{
    if (uint32_t(ctx.lr) == 0x80693B20 && ctx.r3.u32 == 43 && ctx.r4.u32 == 0x40000)
    {
        ctx.r3.u64 = 18;
        ctx.r4.u64 = 0xE0000;
    }
    HLE_ORIG(alloc__13gfHeapManagerFQ25Heaps8HeapTypeUll)(ctx, base);
}

// PM_MUOBJ_LOG=1: MuObject::create(ResFile*, name, anim, ResFile*, heap) arguments (menu objects
// built from archive models; a null ResFile data pointer crashes inside create).
HLE_DECLARE_ORIG(create__8MuObjectFPQ34nw4r3g3d7ResFilePCciPQ34nw4r3g3d7ResFileQ25Heaps8HeapType);
HLE(create__8MuObjectFPQ34nw4r3g3d7ResFilePCciPQ34nw4r3g3d7ResFileQ25Heaps8HeapType)
{
    static const bool log = std::getenv("PM_MUOBJ_LOG") != nullptr;
    if (log)
    {
        uint32_t f1 = ctx.r3.u32, f2 = ctx.r6.u32, name = ctx.r4.u32;
        std::fprintf(stderr, "[muobj] create res %08X (data %08X) name %s anim %d res2 %08X (data %08X) heap %u lr %08X\n",
            f1, f1 ? mem::Read32(f1) : 0, name ? (const char*)mem::Host(name) : "(null)", ctx.r5.s32,
            f2, f2 ? mem::Read32(f2) : 0, ctx.r7.u32, uint32_t(ctx.lr));
    }
    HLE_ORIG(create__8MuObjectFPQ34nw4r3g3d7ResFilePCciPQ34nw4r3g3d7ResFileQ25Heaps8HeapType)(ctx, base);
}

// Mod fighters whose data lacks what common code asks for. REX Sora (kind 162): FitSoraMotionEtc.pac
// has 17 item anims (vanilla fighters ~41: no ItemSwing/ItemShoot/ItemLauncher/...), its model 100
// bones while common item/effect code asks for node 0x66. A CPU Sora using such an item crashed
// ~1 match in 2 (items on; REX is normally played items off). Hardware would fault too (null and
// past-MEM2 reads). Guards (no effect with complete data):
// - change motion (sora_melee fn_27_16CC0 807216D4 -> anim lookup 8071FBB8, lr 807217BC) to a motion
//   without anim: uses motion 0's anim (Wait1) so the motion has a length and its status ends
//   (skipping the bind alone left Sora stuck in the motion).
// - nw4r AnmObjChr bind (fn_80199DF8, sora_melee 80721CE8) with a null anim object: skipped (it reads
//   anim+0x14 and calls anim's vtable). Returns 0 = no previous object.
// - ResMdl::GetResNode(index) past the node dictionary: null ResNode (callers check it, e.g.
//   fn_80047A50 from soModelModuleImpl::setUpMtx node 0x66).
// PM_ANMCHR_LOG=1 logs each skip.
static bool CompatLog()
{
    static const bool log = std::getenv("PM_ANMCHR_LOG") != nullptr;
    return log;
}

ORIG(8071FBB8);
HOOK(8071FBB8)
{
    const PPCContext in = ctx;
    orig_sub_8071FBB8(ctx, base);
    if (ctx.r3.u32 == 0 && uint32_t(in.lr) == 0x807217BCu && in.r4.u32 != 0)
    {
        if (CompatLog())
            std::printf("[anmchr] motion %X has no anim -> motion 0's anim\n", in.r4.u32);
        ctx = in;
        ctx.r4.u64 = 0;
        orig_sub_8071FBB8(ctx, base);
    }
}

HLE_DECLARE_ORIG(fn_80199DF8);
HLE(fn_80199DF8)
{
    if (ctx.r5.u32 == 0)
    {
        if (CompatLog())
            std::printf("[anmchr] null anim bind skipped (this %08X, slot %u) lr %08X\n", ctx.r3.u32, ctx.r4.u32, uint32_t(ctx.lr));
        ctx.r3.u64 = 0;
        return;
    }
    HLE_ORIG(fn_80199DF8)(ctx, base);
}

static bool NodeIndexValid(uint8_t* base, uint32_t mdl, uint32_t index)
{
    const uint32_t dic = mdl ? PPC_LOAD_U32(mdl + 20) : 0; // ResMdl node ResDic offset
    if (dic && index >= PPC_LOAD_U32(mdl + dic + 4))       // ResDic numData
    {
        if (CompatLog())
            std::printf("[anmchr] GetResNode(%u) past %u nodes -> null\n", index, PPC_LOAD_U32(mdl + dic + 4));
        return false;
    }
    return true;
}

HLE_DECLARE_ORIG(GetResNode__Q34nw4r3g3d6ResMdlCFUl);
HLE(GetResNode__Q34nw4r3g3d6ResMdlCFUl)
{
    if (!NodeIndexValid(base, PPC_LOAD_U32(ctx.r3.u32), ctx.r4.u32))
    {
        ctx.r3.u64 = 0;
        return;
    }
    HLE_ORIG(GetResNode__Q34nw4r3g3d6ResMdlCFUl)(ctx, base);
}

HLE_DECLARE_ORIG(GetResNode__Q34nw4r3g3d6ResMdlCFi);
HLE(GetResNode__Q34nw4r3g3d6ResMdlCFi)
{
    if (ctx.r4.s32 >= 0 && !NodeIndexValid(base, PPC_LOAD_U32(ctx.r3.u32), ctx.r4.u32))
    {
        ctx.r3.u64 = 0;
        return;
    }
    HLE_ORIG(GetResNode__Q34nw4r3g3d6ResMdlCFi)(ctx, base);
}

// soModelModuleImpl::setUpMtx(id) (sora_melee, fixed at 807143D0 in P+/REX): an id >= the model's
// first virtual id is looked up in its {start, count, table} ranges into 8(r1); with no range
// matching (REX Sora, id 0x66) 8(r1) stays uninitialized and becomes the node index. Pre-set that
// slot of the callee frame (r1 - 48 + 8) to node 0 (root).
ORIG(807143D0);
HOOK(807143D0)
{
    PPC_STORE_U32(ctx.r1.u32 - 40, 0);
    orig_sub_807143D0(ctx, base);
}

// ftCommonDataAccesser::getData(kind) (sora_melee 8084FE8C) returns a fighter kind's common data,
// set only for kinds in the match. Final Smash victim statuses hard-code the base fighter's kind:
// REX Blood (71, a Captain Falcon clone, ft_blood.rel) catching Mega Man -> fn_27_18FB48 reads
// getData(9)[144] with no Falcon loaded -> null+0x90 (hardware would fault too; 1 in 4 matches).
// A null result falls back to a loaded kind whose BrawlEx FighterConfig module has the same REL id
// as the asked kind's (clones keep their base's module id: ft_blood/ft_captain = 100).
static int FighterRelId(uint32_t kind)
{
    static std::map<uint32_t, int> cache;
    auto it = cache.find(kind);
    if (it != cache.end())
        return it->second;
    int id = -1;
    char cfg[32];
    std::snprintf(cfg, sizeof(cfg), "Fighter%02X.dat", kind);
    std::ifstream f(modpaths::Pf() / "BrawlEx" / "FighterConfig" / cfg, std::ios::binary);
    char name[33] = {};
    if (f.seekg(0x90) && f.read(name, 32))
    {
        for (const auto& dir : { modpaths::Pf() / "module", g_root / "Disc" / "DATA" / "files" / "module" })
        {
            std::ifstream r(dir / name, std::ios::binary);
            unsigned char b[4];
            if (r.read((char*)b, 4))
            {
                id = (b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
                break;
            }
        }
    }
    return cache[kind] = id;
}

ORIG(8084FE8C);
HOOK(8084FE8C)
{
    const PPCContext in = ctx;
    orig_sub_8084FE8C(ctx, base);
    if (ctx.r3.u32 != 0)
        return;
    const int id = FighterRelId(in.r4.u32);
    if (id <= 0)
        return;
    for (uint32_t k = 0; k < 256; ++k)
    {
        if (k == in.r4.u32)
            continue;
        PPCContext c = in;
        c.r4.u64 = k;
        orig_sub_8084FE8C(c, base);
        if (c.r3.u32 && FighterRelId(k) == id)
        {
            if (CompatLog())
                std::printf("[anmchr] getData(%u) null -> clone kind %u (module id %d) lr %08X\n", in.r4.u32, k, id, uint32_t(in.lr));
            ctx.r3.u64 = c.r3.u32;
            return;
        }
    }
}

#ifdef PM_REX
// REX Gecko C2 at sora_melee 80761624 (fn_27_56BEC, block 8055F560): checks its caller by LR - 807689A8
// runs the original instruction only, 80762098 uses r31, any other caller r28 - and reads [r8+12]. Caller
// 80769234 (fn_27_5E214) has r28 = a vtable result (1 there, rex_classic 2026-11-11 crash: read 0xD;
// hardware would fault too). With r28 not a pointer, that caller takes the C2's first (no-op) path.
ORIG(80761600);
HOOK(80761600)
{
    const uint32_t lr = uint32_t(ctx.lr);
    if (lr == 0x80769238u && (ctx.r28.u32 < 0x80000000u || ctx.r28.u32 >= 0x94000000u))
    {
        if (CompatLog())
            std::printf("[anmchr] C2 80761624 from 80769234 with r28 %08X: original path\n", ctx.r28.u32);
        ctx.lr = 0x807689A8u;
        orig_sub_80761600(ctx, base);
        ctx.lr = lr;
        return;
    }
    orig_sub_80761600(ctx, base);
}

// Classic intro (sora_menu_intro fn_13_134C): fighter kind r7 -> the file "/menu/intro/enter/chr%04d.brres" (r4)
// and its animation names (r5, r6). REX 0.5 Hotfix 1 has no file for ids 74, 89, 97, 106, 138: such a random
// opponent left the resource null and fn_800B2830 wrote to it (guest 0xD0). Hardware would fault too. Those show
// Mario's card (kind 0, on the disc); the name and the match are not affected.
ORIG(826C434C);
HOOK(826C434C)
{
    const uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32, r5 = ctx.r5.u32, r6 = ctx.r6.u32, r8 = ctx.r8.u32;
    orig_sub_826C434C(ctx, base);
    const std::string path = reinterpret_cast<const char*>(mem::Host(r4));
    if (path.rfind("/menu/intro/enter/", 0) != 0)
        return;
    std::error_code ec;
    const std::filesystem::path rel(path.substr(1));
    if (std::filesystem::exists(modpaths::ResolveCase(modpaths::Pf(), rel), ec) ||
        std::filesystem::exists(g_root / "Disc" / "DATA" / "files" / rel, ec))
        return;
    std::printf("[intro] %s is not in the mod: showing the card of fighter 0\n", path.c_str());
    ctx.r3.u64 = r3, ctx.r4.u64 = r4, ctx.r5.u64 = r5, ctx.r6.u64 = r6, ctx.r7.u64 = 0, ctx.r8.u64 = r8;
    orig_sub_826C434C(ctx, base);
}

// Wario's bike model (forge issue #15: a match with Wario crashed at gameframe 92, guest write 0x11C in sora_melee
// 807132F8 = fn_27_88E4, the model module construct right after "fighter instance create WARIOMAN"). That construct
// is the bike article's: it asks the resource module's model getter (8077A40C: r4 file index, r5 archive id, 0xFFFF
// = the default of the module's id accessor) and gets archive 8 (the accessor's model and motion ids are both 8).
// No file is ever loaded into archive 8 under REX, so the ResFile, the ResMdl and the ScnMdl come back null and the
// next store faults (hardware too). In Project+ the same lookup lands in Wario's FitWarioMotionEtc.pac archive
// (id 3 there), whose first sub-archive holds the bike model (ItmWarioBike_*; that sub-archive is byte-identical
// in REX, where FitWarioMotionEtc.pac is archive 5). Only for fn_27_88E4's call (lr 8071336C, which cannot take
// a null) and only when the default archive gives nothing: the loaded archive whose model file `index` is a
// "WarioBike" brres is used instead. Anything else stays as it was (and still faults, so it shows in logs).
namespace
{
    bool BrresHas(uint32_t data, const char* name)
    {
        if (data < 0x80000000u || data >= 0x94000000u || mem::Read32(data) != 0x62726573u) // "bres"
            return false;
        const uint32_t size = mem::Read32(data + 8);
        if (size < 0x10 || size > 0x01000000u)
            return false;
        const uint8_t* p = mem::Host(data);
        const size_t n = std::strlen(name);
        return std::search(p, p + size, name, name + n) != p + size;
    }
}
ORIG(8077A40C);
HOOK(8077A40C)
{
    const uint32_t index = ctx.r4.u32, id = ctx.r5.u32;
    const PPCContext in = ctx;
    orig_sub_8077A40C(ctx, base);
    if (ctx.r3.u32 != 0 || id != 0xFFFFu || uint32_t(in.lr) != 0x8071336Cu)
        return;
    for (uint32_t alt = 0; alt < 64; alt++)
    {
        ctx = in;
        ctx.r5.u64 = alt;
        orig_sub_8077A40C(ctx, base);
        if (ctx.r3.u32 && BrresHas(ctx.r3.u32, "WarioBike"))
        {
            if (CompatLog())
                std::printf("[anmchr] bike model: default archive empty, archive %u file %u -> %08X\n", alt, index, ctx.r3.u32);
            return;
        }
    }
    ctx = in;
    orig_sub_8077A40C(ctx, base);
}
#endif
// ResFile dictionary entry count (fn_8018F394: data = *this, dictionary at data+0x28) on a ResFile whose
// data is null: 0 entries instead of a null read. REX Wario's bike article (sora_melee 807132F8, lr
// 80713470) crashed a friend's match at gameframe 92 on Wily Castle (0.1.5 log, 2026-11-13; see 8077A40C).
HLE_DECLARE_ORIG(fn_8018F394);
HLE(fn_8018F394)
{
    if (ctx.r3.u32 == 0 || PPC_LOAD_U32(ctx.r3.u32) == 0)
    {
        if (CompatLog())
            std::printf("[anmchr] ResFile count on null data -> 0 (lr %08X)\n", uint32_t(ctx.lr));
        ctx.r3.u64 = 0;
        return;
    }
    HLE_ORIG(fn_8018F394)(ctx, base);
}

#endif
