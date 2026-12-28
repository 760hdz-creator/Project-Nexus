// GX bridge: guest GX FIFO bytes -> Aurora (GX on WebGPU).
//
// The guest GX SDK runs unmodified; its FIFO bytes arrive in gxfifo::gpu (hle/gx_fifo.cpp).
// Aurora's command processor accepts the real GX command stream plus its own escape opcode
// (GX_AURORA 0x50) for things that need host pointers. We walk the guest stream command by
// command and pass it through, except:
//   - CP array bases 0xA0-0xAF (physical)   -> GX_AURORA_LOAD_ARRAYBASE (host pointer)
//   - texture image / TLUT loads (physical) -> GX_AURORA_LOAD_TEXOBJ / LOAD_TLUT before draws
//   - EFB copies                            -> LOAD_COPY_SRC/DST/DEST, LOAD_DISP_COPY_SRC
//   - CALL_DL                               -> the guest display list is walked inline
// Aurora's own GX API is never used except GXCallDisplayList (submit bytes) and VIConfigure.
#include <string>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/gfx.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_video.h>
#include <SDL3/SDL_joystick.h>
#include <SDL3/SDL_gamepad.h>
#include "../memory.h"
#include "icon_rgba.h"
#include "gfx_settings.h"
#include "../gc_adapter.h"
#include <SDL3/SDL_timer.h>

extern std::filesystem::path g_root;

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

extern "C" void GXCallDisplayList(const void* data, uint32_t nbytes); // Aurora (host)
extern "C" uint64_t pm_aurora_draws(int which);
extern "C" void VIConfigure(const void* rm);                           // Aurora (host)
// Aurora readback (include/dolphin/gx/GXAurora.h)
struct AuroraReadbackDest { uint64_t key; void* dest; uint32_t size; uint8_t found; };
extern "C" uint64_t AuroraReadbackCreateStream();
extern "C" uint8_t AuroraReadbackCaptureColor(uint64_t stream, uint64_t key, uint32_t* width, uint32_t* height);
extern "C" uint8_t AuroraReadbackGet(uint64_t stream, AuroraReadbackDest* dests, uint32_t count);

namespace controls { void Draw(); bool Open(); }
namespace settings_menu { void Draw(); }
namespace gxfifo { extern std::vector<uint8_t> gpu; extern bool linked; extern uint32_t cpuBase, gpObj; }
namespace vi { extern uint32_t renderMode; }
extern "C" { void AuroraSetMaxAspect(float aspect); void AuroraGetRenderSize(uint32_t* width, uint32_t* height); }
int64_t PmReadsInScene(const char* scene, uint32_t visit); // hle/pad.cpp

namespace
{
    // Aurora escape (include/dolphin/gx/GXCommandList.h, GXAurora.h)
    constexpr uint8_t GX_AURORA = 0x50;
    enum : uint16_t
    {
        A_LOAD_ARRAYBASE = 0x0010, A_LOAD_TEXOBJ = 0x0030, A_LOAD_TLUT = 0x0031,
        A_LOAD_COPY_SRC = 0x0035, A_LOAD_COPY_DST = 0x0036, A_LOAD_COPY_DEST = 0x0037,
        A_LOAD_DISP_COPY_SRC = 0x003B,
    };
    constexpr uint32_t MAX_TLUTS = 20;

    bool initialized = false, failed = false;
    std::vector<uint8_t> out;
    uint64_t frameCount = 0;

    // Shadow state needed to split the stream and to build Aurora commands.
    uint32_t vcdLo = 0, vcdHi = 0;
    uint32_t vat[8][3] = {};
    struct TexMap { uint32_t mode0 = 0, mode1 = 0, image0 = 0, image3 = 0, tlut = 0; bool dirty = false; } tex[8];
    uint32_t tlutLoad0 = 0;

    // Ultrawide (gfx_wide=wide), matches only. The game draws a 16:9 view; on a wider picture the projection is
    // narrowed by wideK, so 3D shows more at the sides and the HUD keeps its shape in the middle. Draw time only:
    // the game's own state never changes, so online matches are not affected. Left alone: viewports that do not
    // span the screen (render to texture) and flat quads that cover the screen (fades, screen copies).
    int wideMode = 0; // 0 bars, 1 ultrawide, 2 stretched
    float wideK = 1, wideNow = 1;
    float xfPos[256] = {}, xfView[6] = {}, xfProj[7] = {};
    uint32_t matIdx = 0;
    float F32(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
    uint32_t U32(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
    void TrackXf(uint32_t addr, uint32_t v)
    {
        if (addr < 256) xfPos[addr] = F32(v);
        else if (addr == 0x1018) matIdx = v;
        else if (addr >= 0x101A && addr <= 0x101F) xfView[addr - 0x101A] = F32(v);
        else if (addr >= 0x1020 && addr <= 0x1026) xfProj[addr - 0x1020] = addr == 0x1026 ? float(v) : F32(v);
    }
    struct TlutLoad { uint32_t addr = 0; uint16_t entries = 0; } tmemTlut[1024]; // by TMEM line offset
    uint32_t copySrc = 0, copySize = 0, copyDest = 0, peCtrl = 0;
    uint32_t loggedUnknown = 0, loggedBig = 0;
    bool traceGx = false; // PM_GX_TRACE=<frame>: dump that frame's commands
    const uint64_t traceFrame = std::getenv("PM_GX_TRACE") ? std::strtoull(std::getenv("PM_GX_TRACE"), nullptr, 10) : ~0ull;

    // Debug screenshots: PM_SCREENSHOT_DIR=<dir> [PM_SCREENSHOT_EVERY=<frames>] reads the EFB back
    // (Aurora readback) right before a display copy and saves it as BMP a few frames later.
    // Not on the null backend (black frames; in multi-instance tests they overwrote the real ones).
    const char* shotDir = std::getenv("PM_GFX_BACKEND") && !std::strcmp(std::getenv("PM_GFX_BACKEND"), "null") ? nullptr : std::getenv("PM_SCREENSHOT_DIR");
    int shotEvery = std::getenv("PM_SCREENSHOT_EVERY") ? std::atoi(std::getenv("PM_SCREENSHOT_EVERY")) : 300;
    uint64_t shotStream = 0, shotKey = 0;
    uint32_t shotW = 0, shotH = 0;
    bool shotWanted = false;
    uint32_t traceDraws = 0; // PM_SHOT_AFTER_DRAW=<n>: in the PM_GX_TRACE frame, capture after draw n
    const uint32_t traceShotDraw = std::getenv("PM_SHOT_AFTER_DRAW") ? uint32_t(std::atoi(std::getenv("PM_SHOT_AFTER_DRAW"))) : 0;
    // Every SDL joystick (name, VID:PID, gamepad or not) when the set changes, for Collect logs. A device that is
    // not a gamepad gets no input (Aurora opens gamepads only): e.g. a third-party adapter without an SDL mapping.
    void LogJoysticks()
    {
        static int last = -1;
        int n = 0;
        SDL_JoystickID* ids = SDL_GetJoysticks(&n);
        if (n != last)
        {
            last = n;
            std::printf("[pad] %d controller device(s)\n", n);
            for (int i = 0; i < n; ++i)
            {
                const char* name = SDL_GetJoystickNameForID(ids[i]);
                std::printf("[pad]   '%s' %04X:%04X %s\n", name ? name : "?", SDL_GetJoystickVendorForID(ids[i]),
                            SDL_GetJoystickProductForID(ids[i]), SDL_IsGamepad(ids[i]) ? "gamepad" : "NOT a gamepad (no mapping, ignored)");
            }
            std::fflush(stdout);
        }
        SDL_free(ids);
    }

    void RequestCapture();
    void PollCapture();

    inline uint32_t Guest(uint32_t phys) { return (phys & 0x1FFFFFFF) | 0x80000000; }
    inline uint64_t HostPtr(uint32_t phys) { return uint64_t(uintptr_t(mem::Host(Guest(phys)))); }
    inline uint32_t RegionLeft(uint32_t phys)
    {
        uint32_t g = Guest(phys);
        if (g >= mem::MEM1_BASE && g < mem::MEM1_BASE + mem::MEM1_SIZE) return mem::MEM1_BASE + mem::MEM1_SIZE - g;
        if (g >= mem::MEM2_BASE && g < mem::MEM2_BASE + mem::MEM2_SIZE) return mem::MEM2_BASE + mem::MEM2_SIZE - g;
        return 0;
    }

    void Put8(uint8_t v) { out.push_back(v); }
    void Put16(uint16_t v) { Put8(uint8_t(v >> 8)); Put8(uint8_t(v)); }
    void Put32(uint32_t v) { Put16(uint16_t(v >> 16)); Put16(uint16_t(v)); }
    void Put64(uint64_t v) { Put32(uint32_t(v >> 32)); Put32(uint32_t(v)); }
    void PutAurora(uint16_t sub) { Put8(GX_AURORA); Put16(sub); }
    void PutBP(uint32_t v) { Put8(0x61); Put32(v); }

    inline uint32_t Bits(uint32_t v, int shift, int size) { return (v >> shift) & ((1u << size) - 1); }

    // Bytes per vertex for vertex format `fmt` from VCD + VAT (GX hardware register layout).
    uint32_t VertexSize(uint32_t fmt)
    {
        const uint32_t a = vat[fmt][0], b = vat[fmt][1], c = vat[fmt][2];
        uint32_t size = 0;
        for (int i = 0; i < 9; i++) // PNMTXIDX, TEX0-7MTXIDX: direct u8
            size += Bits(vcdLo, i, 1);
        auto compSize = [](uint32_t type) { return type <= 1 ? 1u : type <= 3 ? 2u : 4u; }; // u8 s8 u16 s16 f32
        auto indexed = [](uint32_t mode) { return mode == 2 ? 1u : 2u; };
        // POS
        if (uint32_t m = Bits(vcdLo, 9, 2))
            size += m == 1 ? (Bits(a, 0, 1) ? 3 : 2) * compSize(Bits(a, 1, 3)) : indexed(m);
        // NRM (cnt 0: N, 1: NBT; NBT3 with NormalIndex3 = three indices)
        if (uint32_t m = Bits(vcdLo, 11, 2))
        {
            uint32_t n = Bits(a, 9, 1) ? 9 : 3;
            if (m == 1) size += n * compSize(Bits(a, 10, 3));
            else size += (n == 9 && Bits(a, 31, 1) ? 3 : 1) * indexed(m);
        }
        // CLR0/1
        static const uint32_t clrSize[8] = { 2, 3, 4, 2, 3, 4, 4, 4 };
        for (int i = 0; i < 2; i++)
            if (uint32_t m = Bits(vcdLo, 13 + i * 2, 2))
                size += m == 1 ? clrSize[Bits(a, 14 + i * 4, 3)] : indexed(m);
        // TEX0-7: (cnt bit, fmt shift) per coordinate
        const struct { const uint32_t* reg; int cnt; int fmt; } texFmt[8] = {
            { &a, 21, 22 }, { &b, 0, 1 }, { &b, 9, 10 }, { &b, 18, 19 }, { &b, 27, 28 }, { &c, 5, 6 }, { &c, 14, 15 }, { &c, 23, 24 } };
        for (int i = 0; i < 8; i++)
            if (uint32_t m = Bits(vcdHi, i * 2, 2))
                size += m == 1 ? (Bits(*texFmt[i].reg, texFmt[i].cnt, 1) ? 2 : 1) * compSize(Bits(*texFmt[i].reg, texFmt[i].fmt, 3)) : indexed(m);
        return size;
    }

    // Tlut slots: Aurora keeps MAX_TLUTS; we key them by TMEM offset.
    uint32_t tlutSlotKey[MAX_TLUTS];
    bool tlutSlotUsed[MAX_TLUTS];
    uint32_t tlutNext = 0;
    uint32_t TlutSlot(uint32_t tmem)
    {
        for (uint32_t i = 0; i < MAX_TLUTS; i++)
            if (tlutSlotUsed[i] && tlutSlotKey[i] == tmem)
                return i;
        uint32_t s = tlutNext++ % MAX_TLUTS;
        tlutSlotUsed[s] = true;
        tlutSlotKey[s] = tmem;
        return s;
    }

    void FlushTextures()
    {
        for (uint32_t i = 0; i < 8; i++)
        {
            TexMap& t = tex[i];
            if (!t.dirty || t.image3 == 0)
                continue;
            t.dirty = false;
            uint32_t fmt = Bits(t.image0, 20, 4);
            uint32_t tlutSlot = 0;
            if (fmt >= 8 && fmt <= 10) // C4 C8 C14X2
            {
                uint32_t tmem = Bits(t.tlut, 0, 10);
                const TlutLoad& l = tmemTlut[tmem];
                tlutSlot = TlutSlot(tmem);
                PutAurora(A_LOAD_TLUT);
                Put8(uint8_t(tlutSlot));
                Put64(l.addr ? HostPtr(l.addr) : 0);
                Put32(Bits(t.tlut, 10, 2)); // GXTlutFmt
                Put16(l.entries);
                Put32(0); Put32(0);         // tlutObjId/version 0: Aurora hashes contents
            }
            uint32_t minFilter = Bits(t.mode0, 5, 3);
            bool mips = (minFilter & 3) != 0 && Bits(t.mode1, 8, 8) != 0;
            PutAurora(A_LOAD_TEXOBJ);
            Put8(uint8_t(i));
            Put64(HostPtr(Bits(t.image3, 0, 24) << 5));
            Put32(Bits(t.image0, 0, 10) + 1);
            Put32(Bits(t.image0, 10, 10) + 1);
            Put32(fmt);
            Put32(tlutSlot);
            Put8(mips ? 1 : 0);
            Put32(0); Put32(0); // texObjId/version 0: Aurora hashes contents
        }
    }

    // EFB -> texture copy format (BP 0x52) as a GXTexFmt (including _GX_TF_CTF / _GX_TF_ZTF).
    uint32_t CopyTexFormat(uint32_t v)
    {
        uint32_t real = Bits(v, 4, 3) | (Bits(v, 3, 1) << 3);
        bool depth = Bits(peCtrl, 0, 3) == 3; // GX_PF_Z24
        if (depth)
        {
            static const uint32_t z[16] = { 0x30, 0x11, 0x11, 0x13, 0x13, 0x16, 0x16, 0x16, 0x11, 0x39, 0x3A, 0x13, 0x3C, 0x16, 0x16, 0x16 };
            return z[real];
        }
        if (Bits(v, 15, 1)) // intensity
        {
            static const uint32_t ia[16] = { 0, 1, 2, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
            return ia[real];
        }
        static const uint32_t c[16] = { 0x20, 0x28, 0x22, 0x23, 4, 5, 6, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 6, 6, 6 };
        return c[real];
    }

    // BP shadow with the hardware write mask (reg 0xFE masks the next BP write only).
    // Aurora applies masks too, but we consume some registers ourselves, so masks are resolved
    // here and Aurora always receives full values.
    uint32_t bpShadow[256] = {};
    uint32_t bpMask = 0xFFFFFF;

    void HandleBP(uint32_t v)
    {
        uint32_t reg = v >> 24;
        if (reg == 0xFE)
        {
            bpMask = v & 0xFFFFFF;
            return;
        }
        v = (reg << 24) | (((bpShadow[reg] & ~bpMask) | (v & bpMask)) & 0xFFFFFF);
        bpMask = 0xFFFFFF;
        bpShadow[reg] = v;
        if ((reg >= 0x80 && reg <= 0x9B) || (reg >= 0xA0 && reg <= 0xBB))
        {
            uint32_t idx = reg & 0x1F, map = (idx & 3) + (reg >= 0xA0 ? 4 : 0);
            TexMap& t = tex[map];
            switch (idx / 4)
            {
            case 0: t.mode0 = v; break;
            case 1: t.mode1 = v; break;
            case 2: t.image0 = v; break;
            case 5: t.image3 = v; break;
            case 6: t.tlut = v; break;
            }
            t.dirty = true;
            PutBP(v);
            return;
        }
        switch (reg)
        {
        case 0x43: peCtrl = v; break;
        case 0x59:
        {
            // Scissor box offset. The SDK writes (x + 342) >> 1 and hardware subtracts it; Aurora's
            // own GXSetScissorBoxOffset writes (x - 342) >> 1 and bp_scissor adds it (signed).
            // Negate both 10-bit fields, or every draw is scissored ~684 px off the EFB.
            // Exact only near offset 0 (Aurora sign-extends 9 bits, viewport -2 fix assumes 0): flag others.
            static uint32_t lastOdd = 0x5902ACAB;
            if (v != 0x5902ACAB && v != lastOdd)
            {
                lastOdd = v;
                std::printf("[gx] unusual scissor box offset %08X (frame %llu)\n", v, (unsigned long long)frameCount);
            }
            uint32_t ox = (0u - Bits(v, 0, 10)) & 0x3FF, oy = (0u - Bits(v, 10, 10)) & 0x3FF;
            v = (v & 0xFF000000) | (oy << 10) | ox;
            break;
        }
        case 0x49: copySrc = v; return;
        case 0x4A: copySize = v; return;
        case 0x4B: copyDest = v; return;
        case 0x64: tlutLoad0 = v; return;
        case 0x65:
        {
            uint32_t tmem = Bits(v, 0, 10);
            tmemTlut[tmem] = { Bits(tlutLoad0, 0, 24) << 5, uint16_t(Bits(v, 10, 11) * 16) };
            for (auto& t : tex)
                t.dirty = true;
            return;
        }
        case 0x52:
        {
            uint32_t x = Bits(copySrc, 0, 10), y = Bits(copySrc, 10, 10);
            uint32_t w = Bits(copySize, 0, 10) + 1, h = Bits(copySize, 10, 10) + 1;
            if (Bits(v, 14, 1))
            {
                if (std::getenv("PM_GX_SELFTEST")) // debug: green quad from raw, fully specified GX state
                {
                    auto xf = [](uint16_t addr, std::initializer_list<uint32_t> words) {
                        Put8(0x10); Put32((uint32_t(words.size() - 1) << 16) | addr);
                        for (uint32_t w : words) Put32(w);
                    };
                    auto fl = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
                    auto cp = [](uint8_t a, uint32_t v) { Put8(0x08); Put8(a); Put32(v); };
                    PutBP(0x00000010);                 // genmode: 1 chan, 0 texgens, 1 stage, no cull
                    xf(0x1009, { 1 }); xf(0x103F, { 0 });
                    xf(0x100E, { 1 }); xf(0x1010, { 1 }); // color/alpha0 from vertex, no lighting
                    PutBP(0xC008FFFA); PutBP(0xC108FFD0); // PASSCLR
                    PutBP(0x2800003F);                 // tref: no tex, COLOR0A0
                    PutBP(0xF6000004); PutBP(0xF700000E); // identity swap table 0
                    PutBP(0x41000018); PutBP(0x40000000); PutBP(0xF33F0000); PutBP(0x42000000);
                    PutBP(0x20156156); PutBP(0x213D5335); PutBP(0x5902ACAB);
                    xf(0x101A, { fl(320), fl(-240), fl(16777215), fl(662), fl(582), fl(16777215) });
                    xf(0x1020, { fl(2.f / 640), fl(-1), fl(-1.f / 240), fl(1), fl(-1), fl(-1), 1 });
                    xf(0x0000, { fl(1), 0, 0, 0, 0, fl(1), 0, 0, 0, 0, fl(1), 0 });
                    cp(0x30, 0x3CF3CF00); xf(0x1018, { 0x3CF3CF00 });
                    cp(0x50, 0x2200); cp(0x60, 0); xf(0x1008, { 1 }); // XF input: color0 present
                    cp(0x77, 0x40016009); cp(0x87, 0x80000000); cp(0x97, 0);
                    vcdLo = 0x2200; vcdHi = 0; vat[7][0] = 0x40016009; vat[7][1] = 0x80000000; vat[7][2] = 0;
                    Put8(0x87); Put16(4);
                    const float q[4][2] = { { 400, 300 }, { 600, 300 }, { 600, 450 }, { 400, 450 } };
                    for (auto& p : q) { Put32(fl(p[0])); Put32(fl(p[1])); Put32(fl(-0.5f)); Put32(0x00FF00FF); }
                }
                if (std::getenv("PM_GX_TESTCLEAR")) // debug: red box via Aurora's own clear
                {
                    PutAurora(0x0052);
                    Put8(0x03);
                    Put32(100); Put32(100); Put32(200); Put32(150);
                    Put8(255); Put8(0); Put8(0); Put8(255);
                    Put32(0xFFFFFF);
                }
                if (shotWanted)
                    RequestCapture();
                PutAurora(A_LOAD_DISP_COPY_SRC);
                Put32(x); Put32(y); Put32(w); Put32(h);
            }
            else
            {
                bool half = Bits(v, 9, 1);
                PutAurora(A_LOAD_COPY_SRC);
                Put32(x); Put32(y); Put32(w); Put32(h);
                PutAurora(A_LOAD_COPY_DST);
                Put32(half ? w / 2 : w); Put32(half ? h / 2 : h); Put32(CopyTexFormat(v)); Put8(half ? 1 : 0);
                PutAurora(A_LOAD_COPY_DEST);
                Put64(HostPtr(Bits(copyDest, 0, 24) << 5));
            }
            break;
        }
        }
        PutBP(v);
    }

    // Vertex arrays. Aurora uploads a whole array per frame, so it must get a real size: we only
    // know the base, so the size grows to cover the largest index any draw has used.
    struct Array { uint32_t phys = 0, stride = 0, sent = 0; bool pending = false; } arrays[16];

    void EmitArray(uint32_t i, uint32_t size)
    {
        Array& a = arrays[i];
        size = std::min(size, RegionLeft(a.phys));
        PutAurora(uint16_t(A_LOAD_ARRAYBASE | i));
        Put64(HostPtr(a.phys));
        Put32(size);
        Put8(0); // big-endian data
        a.sent = size;
        a.pending = false;
    }

    void EnsureArray(uint32_t i, uint32_t maxIndex)
    {
        Array& a = arrays[i];
        uint32_t need = (maxIndex + 1) * std::max(a.stride, 4u) + 64;
        if (!a.pending && need <= a.sent)
            return;
        // Aurora copies the whole array into an 8 MiB per-frame storage buffer on every base
        // change, so size it from this base's draws only (a new base starts over).
        uint32_t size = (need + 255) & ~255u;
        EmitArray(i, a.pending ? size : std::max(size, a.sent + a.sent / 2));
    }

    // Before a draw: find the largest index per indexed attribute and size those arrays.
    void PrepareArrays(uint8_t cmd, const uint8_t* verts, uint32_t count)
    {
        const uint32_t a = vat[cmd & 7][0];
        uint32_t vsize = VertexSize(cmd & 7);
        if (vsize == 0 || count == 0)
            return;
        // Walk one vertex layout: (array index, offset, index bytes, index count)
        struct Idx { uint32_t arr, off, bytes, n; } idx[12];
        uint32_t nIdx = 0, off = 0;
        for (int i = 0; i < 9; i++)
            off += Bits(vcdLo, i, 1);
        auto add = [&](uint32_t arr, uint32_t mode, uint32_t directSize, uint32_t n) {
            if (mode == 1) { off += directSize; return; }
            uint32_t bytes = mode == 2 ? 1 : 2;
            idx[nIdx++] = { arr, off, bytes, n };
            off += bytes * n;
        };
        auto comp = [](uint32_t type) { return type <= 1 ? 1u : type <= 3 ? 2u : 4u; };
        if (uint32_t m = Bits(vcdLo, 9, 2)) add(0, m, (Bits(a, 0, 1) ? 3 : 2) * comp(Bits(a, 1, 3)), 1);
        if (uint32_t m = Bits(vcdLo, 11, 2))
        {
            uint32_t nn = Bits(a, 9, 1) ? 9 : 3;
            add(1, m, nn * comp(Bits(a, 10, 3)), nn == 9 && Bits(a, 31, 1) ? 3 : 1);
        }
        static const uint32_t clrSize[8] = { 2, 3, 4, 2, 3, 4, 4, 4 };
        for (uint32_t c = 0; c < 2; c++)
            if (uint32_t m = Bits(vcdLo, 13 + c * 2, 2)) add(2 + c, m, clrSize[Bits(a, 14 + c * 4, 3)], 1);
        const uint32_t b = vat[cmd & 7][1], cc = vat[cmd & 7][2];
        const struct { const uint32_t* reg; int cnt; int fmt; } texFmt[8] = {
            { &a, 21, 22 }, { &b, 0, 1 }, { &b, 9, 10 }, { &b, 18, 19 }, { &b, 27, 28 }, { &cc, 5, 6 }, { &cc, 14, 15 }, { &cc, 23, 24 } };
        for (uint32_t t = 0; t < 8; t++)
            if (uint32_t m = Bits(vcdHi, t * 2, 2))
                add(4 + t, m, (Bits(*texFmt[t].reg, texFmt[t].cnt, 1) ? 2 : 1) * comp(Bits(*texFmt[t].reg, texFmt[t].fmt, 3)), 1);
        for (uint32_t k = 0; k < nIdx; k++)
        {
            uint32_t maxIndex = 0;
            for (uint32_t v = 0; v < count; v++)
                for (uint32_t j = 0; j < idx[k].n; j++)
                {
                    const uint8_t* q = verts + v * vsize + idx[k].off + j * idx[k].bytes;
                    uint32_t x = idx[k].bytes == 1 ? q[0] : uint32_t((q[0] << 8) | q[1]);
                    if (x != (idx[k].bytes == 1 ? 0xFFu : 0xFFFFu)) // all-ones index = skip vertex attribute
                        maxIndex = std::max(maxIndex, x);
                }
            EnsureArray(idx[k].arr, maxIndex);
        }
    }

    // A flat (orthographic) draw of a few vertices that reaches both sides of the screen.
    bool CoversScreen(uint8_t cmd, const uint8_t* verts, uint32_t count)
    {
        if (xfProj[6] != 1 || count < 3 || count > 16)
            return false;
        const uint32_t a = vat[cmd & 7][0], mode = Bits(vcdLo, 9, 2), type = Bits(a, 1, 3), n = Bits(a, 0, 1) ? 3 : 2;
        const uint32_t vsize = VertexSize(cmd & 7), bytes = type <= 1 ? 1 : type <= 3 ? 2 : 4;
        uint32_t off = 0;
        for (int i = 0; i < 9; i++)
            off += Bits(vcdLo, i, 1);
        if (!mode || !vsize)
            return false;
        const float frac = type == 4 ? 1.f : 1.f / float(1u << Bits(a, 4, 5));
        float lo = 1e9f, hi = -1e9f;
        for (uint32_t v = 0; v < count; v++)
        {
            const uint8_t* p = verts + v * vsize;
            const uint32_t m = (Bits(vcdLo, 0, 1) ? p[0] : matIdx & 63) * 4;
            const uint8_t* q = p + off;
            if (mode > 1)
            {
                const uint32_t at = arrays[0].phys + (mode == 2 ? q[0] : (q[0] << 8 | q[1])) * arrays[0].stride;
                if (RegionLeft(at) < 12)
                    return false;
                q = mem::Host(Guest(at));
            }
            float c[3] = {};
            for (uint32_t k = 0; k < n; k++, q += bytes)
                c[k] = type == 4 ? F32(uint32_t(q[0]) << 24 | q[1] << 16 | q[2] << 8 | q[3])
                     : frac * (type == 0 ? float(q[0]) : type == 1 ? float(int8_t(q[0])) : type == 2 ? float(q[0] << 8 | q[1])
                                                                                                    : float(int16_t(q[0] << 8 | q[1])));
            if (m + 3 >= 256)
                return false;
            const float x = (xfPos[m] * c[0] + xfPos[m + 1] * c[1] + xfPos[m + 2] * c[2] + xfPos[m + 3]) * xfProj[0] + xfProj[1];
            lo = std::min(lo, x), hi = std::max(hi, x);
        }
        return lo <= -0.98f && hi >= 0.98f;
    }

    // Before a draw: the projection this draw needs.
    void WideProjection(uint8_t cmd, const uint8_t* verts, uint32_t count)
    {
        const bool screen = xfView[0] > 300 && xfView[0] < 340; // half the viewport's width
        const float want = wideK < 1 && screen && !CoversScreen(cmd, verts, count) ? wideK : 1;
        if (want == wideNow)
            return;
        wideNow = want;
        Put8(0x10), Put32(6u << 16 | 0x1020); // Aurora takes the whole block only
        for (int i = 0; i < 6; i++)
            Put32(U32(i < 2 ? xfProj[i] * want : xfProj[i]));
        Put32(uint32_t(xfProj[6]));
    }

    void HandleCP(uint8_t addr, uint32_t v)
    {
        if (addr >= 0xA0 && addr <= 0xAF)
        {
            Array& a = arrays[addr & 0xF];
            a.phys = v & 0x3FFFFFFF;
            a.pending = true;
            if ((addr & 0xF) >= 12) // matrix/light arrays for indexed XF loads: never uploaded whole
                EmitArray(addr & 0xF, 0x10000 * 16);
            return;
        }
        if (addr >= 0xB0 && addr <= 0xBF)
            arrays[addr & 0xF].stride = v & 0xFF;
        if (addr == 0x30) matIdx = v;
        if (addr == 0x50) vcdLo = v;
        else if (addr == 0x60) vcdHi = v;
        else if (addr >= 0x70 && addr <= 0x9F) vat[addr & 7][(addr - 0x70) >> 4] = v;
        Put8(0x08); Put8(addr); Put32(v);
    }

    // Walks one complete command stream; returns bytes consumed (a trailing partial command stays).
    size_t Translate(const uint8_t* p, size_t n, int depth)
    {
        size_t i = 0;
        auto be16 = [&](size_t at) { return uint16_t((p[at] << 8) | p[at + 1]); };
        auto be32 = [&](size_t at) { return uint32_t((p[at] << 24) | (p[at + 1] << 16) | (p[at + 2] << 8) | p[at + 3]); };
        while (i < n)
        {
            uint8_t cmd = p[i];
            uint8_t op = cmd & 0xF8;
            size_t need;
            switch (op)
            {
            case 0x00: i++; continue;                                  // NOP
            case 0x08: need = 6; break;                                // CP
            case 0x10: if (n - i < 5) return i; need = 5 + 4 * ((be32(i + 1) >> 16) + 1); break; // XF
            case 0x20: case 0x28: case 0x30: case 0x38: need = 5; break; // indexed XF loads
            case 0x40: need = 9; break;                                // CALL_DL
            case 0x48: need = 1; break;                                // invalidate vertex cache
            case 0x60: need = 5; break;                                // BP
            default:
                if (op >= 0x80 && op <= 0xB8)
                {
                    if (n - i < 3) return i;
                    need = 3 + size_t(be16(i + 1)) * VertexSize(cmd & 7);
                    if (traceGx || (need > 0x10000 && loggedBig++ < 10)) // every frame, for some stages: it filled whole logs
                        std::fprintf(stderr, "[gx] draw %02X count %u vtx %u vcd %08X/%08X vat %08X %08X %08X depth %d | gen %06X z %06X cm0 %06X cm1 %06X ac %06X\n",
                            cmd, be16(i + 1), VertexSize(cmd & 7), vcdLo, vcdHi, vat[cmd & 7][0], vat[cmd & 7][1], vat[cmd & 7][2], depth,
                            bpShadow[0x00] & 0xFFFFFF, bpShadow[0x40] & 0xFFFFFF, bpShadow[0x41] & 0xFFFFFF, bpShadow[0x42] & 0xFFFFFF, bpShadow[0xF3] & 0xFFFFFF);
                    break;
                }
                if (loggedUnknown++ < 10)
                    std::fprintf(stderr, "[gx] unknown FIFO opcode %02X (depth %d, %zu bytes left) - dropping\n", cmd, depth, n - i);
                return n;
            }
            if (n - i < need)
                return i;
            const uint8_t* c = p + i;
            if (traceGx && op < 0x80)
                std::fprintf(stderr, "[gx] %*s%02X %02X%02X%02X%02X%02X\n", depth * 2, "", cmd, need > 1 ? c[1] : 0, need > 2 ? c[2] : 0,
                    need > 3 ? c[3] : 0, need > 4 ? c[4] : 0, need > 5 ? c[5] : 0);
            if (traceGx && op == 0x10)
            {
                uint32_t h = be32(i + 1), cnt = (h >> 16) + 1, addr = h & 0xFFFF;
                if (addr >= 0x1000 || cnt <= 16)
                {
                    std::fprintf(stderr, "[gx] XF %04X:", addr);
                    for (uint32_t k = 0; k < cnt; k++)
                    {
                        uint32_t w = be32(i + 5 + k * 4);
                        float fv; std::memcpy(&fv, &w, 4);
                        std::fprintf(stderr, " %08X(%g)", w, fv);
                    }
                    std::fprintf(stderr, "\n");
                }
            }
            switch (op)
            {
            case 0x20: case 0x28: case 0x30: case 0x38: // indexed XF load: a matrix from an array
            {
                const Array& a = arrays[12 + (op - 0x20) / 8];
                const uint32_t v = be32(i + 1), at = a.phys + (v >> 16) * a.stride, n = Bits(v, 12, 4) + 1, addr = Bits(v, 0, 12);
                if (addr < 256 && RegionLeft(at) >= n * 4)
                    for (uint32_t k = 0; k < n; k++)
                        TrackXf(addr + k, mem::Read32(Guest(at) + k * 4));
                out.insert(out.end(), c, c + need);
                break;
            }
            case 0x08: HandleCP(c[1], be32(i + 2)); break;
            case 0x60: HandleBP(be32(i + 1)); break;
            case 0x10:
            {
                // Viewport origin: the SDK adds 342 (GXSetViewport), Aurora's xf_load_viewport
                // subtracts 340. Move ox/oy (XF 0x101D/0x101E) by -2 so the image is not shifted.
                uint32_t h = be32(i + 1), first = h & 0xFFFF, count = (h >> 16) + 1;
                for (uint32_t k = 0; k < count; k++)
                    TrackXf(first + k, be32(i + 5 + k * 4));
                if (first <= 0x1021 && first + count > 0x1020)
                    wideNow = 1; // passed on as the game wrote it
                size_t at = out.size();
                out.insert(out.end(), c, c + need);
                for (uint32_t r = 0x101D; r <= 0x101E; r++)
                    if (r >= first && r < first + count)
                    {
                        uint8_t* p = out.data() + at + 5 + (r - first) * 4;
                        uint32_t u = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
                        float f;
                        std::memcpy(&f, &u, 4);
                        f -= 2.0f;
                        std::memcpy(&u, &f, 4);
                        p[0] = uint8_t(u >> 24); p[1] = uint8_t(u >> 16); p[2] = uint8_t(u >> 8); p[3] = uint8_t(u);
                    }
                break;
            }
            case 0x40:
            {
                uint32_t addr = be32(i + 1), size = be32(i + 5);
                uint32_t g = Guest(addr);
                if (depth < 4 && size <= RegionLeft(addr))
                    Translate(mem::Host(g), size, depth + 1);
                break;
            }
            default:
                if (op >= 0x80)
                {
                    FlushTextures();
                    PrepareArrays(cmd, c + 3, be16(i + 1));
                    if (wideK < 1 || wideNow < 1)
                        WideProjection(cmd, c + 3, be16(i + 1));
                    if (traceGx && shotDir && ++traceDraws == traceShotDraw)
                    {
                        out.insert(out.end(), c, c + need);
                        RequestCapture();
                        std::fprintf(stderr, "[gx] captured after draw %u\n", traceDraws);
                        i += need;
                        continue;
                    }
                }
                out.insert(out.end(), c, c + need);
                break;
            }
            i += need;
        }
        return i;
    }

    void WideFrame();

    void Init()
    {
        initialized = true;
        AuroraConfig cfg{};
        cfg.appName = "Project Nexus";
        GfxSettings gfx;
        gfx.Load(g_root / "settings.ini");
        cfg.desiredBackend = gfx.backend == "d3d12" ? BACKEND_D3D12 : gfx.backend == "vulkan" ? BACKEND_VULKAN
                           : gfx.backend == "d3d11" ? BACKEND_D3D11 : BACKEND_AUTO;
        cfg.msaa = uint32_t(gfx.msaa);
        cfg.maxTextureAnisotropy = uint16_t(gfx.aniso);
        // PM_GFX_BACKEND=d3d12|d3d11|vulkan|null (default auto). Two-instance tests put one side on Vulkan:
        // two D3D12 instances on one PC hang in Dawn now and then (docs/design_online.md).
        if (const char* b = std::getenv("PM_GFX_BACKEND"))
        {
            const std::string s = b;
            cfg.desiredBackend = s == "d3d12" ? BACKEND_D3D12 : s == "d3d11" ? BACKEND_D3D11 : s == "vulkan" ? BACKEND_VULKAN
                               : s == "null" ? BACKEND_NULL : BACKEND_AUTO;
        }
        cfg.vsync = gfx.vsync;
        if (const char* w = std::getenv("PM_GFX_WIDE")) // fit|wide|stretch (tests: one side of an online match)
            gfx.wide = w;
        wideMode = gfx.wide == "wide" ? 1 : gfx.wide == "stretch" ? 2 : 0;
        cfg.emulateXfb = true;
        cfg.gxProcessingMode = std::getenv("PM_GX_MODE") ? AuroraGxProcessingMode(std::atoi(std::getenv("PM_GX_MODE"))) : GX_PROCESSING_INLINE; // guest memory is read in place: consume before the game moves on
        cfg.iconRGBA8 = const_cast<uint8_t*>(kIconRGBA);
        cfg.iconWidth = kIconWidth;
        cfg.iconHeight = kIconHeight;
        cfg.windowWidth = uint32_t(gfx.width);
        cfg.windowHeight = uint32_t(gfx.height);
        // Zero (cfg{}) put the client area at screen 0,0: title bar off-screen, window could not be dragged.
        cfg.windowPosX = -1;
        cfg.windowPosY = -1;
        cfg.startFullscreen = std::getenv("PM_FULLSCREEN") != nullptr; // set by the launcher
        cfg.mem1Size = 0;
        cfg.mem2Size = 0;
        // PM_CACHE_DIR=<folder>: Aurora's pipeline/Dawn caches go there instead of the user's AppData folder
        // (tests with a cold cache; SDL_GetPrefPath ignores APPDATA on Windows).
        if (const char* c = std::getenv("PM_CACHE_DIR"))
            cfg.cachePath = c;
        // runtime/res/<game>/initial_pipeline_cache.db: pipeline configs this game uses, merged into the player's cache
        // at start and compiled in the background. Without it a new player's first matches skip every draw whose
        // pipeline is still compiling (fighters, HUD or textures missing for seconds; tools/pipeline_seed.py).
        // One per game: the worker warms ~30 pipelines/s, so another game's rows would only delay this one's.
#if defined(PM_REX)
        static const std::string resources = (g_root / "runtime" / "res" / "rex").string();
#elif defined(PM_PPLUS)
        static const std::string resources = (g_root / "runtime" / "res" / "pplus").string();
#else
        static const std::string resources = (g_root / "runtime" / "res" / "brawl").string();
#endif
        cfg.resourcesPath = resources.c_str();
        cfg.logLevel = std::getenv("PM_AURORA_DEBUG") ? LOG_DEBUG : LOG_WARNING;
        cfg.logCallback = [](AuroraLogLevel level, const char* module, const char* msg, unsigned int len) {
            std::fprintf(stderr, "[aurora %d %s] %.*s\n", int(level), module, int(len), msg);
            if (level == LOG_FATAL)
                std::abort();
        };
        if (std::getenv("PM_HEADLESS"))
            cfg.surface.type = AURORA_SURFACE_HEADLESS;
        // Official GameCube adapter (WUP-028 on the WinUSB driver, as set up for Dolphin): SDL reads it only
        // through its built-in libusb, which these hints turn on. Each plugged controller is then a gamepad.
        // Off when no adapter is plugged in (gc_adapter.h: a USB device that does not answer froze the start).
        const bool gcAdapter = SetGcAdapterHints();
        // One flushed line per start-up step: a log that ends here names the step that hung.
        const uint64_t t0 = SDL_GetTicks();
        auto step = [&](const char* what) {
            std::printf("[start] %s (%llu ms)\n", what, (unsigned long long)(SDL_GetTicks() - t0));
            std::fflush(stdout);
        };
        step(gcAdapter ? "graphics device, GameCube adapter found" : "graphics device");
        char arg0[] = "projectm";
        char* argv[] = { arg0, nullptr };
        aurora_initialize(1, argv, &cfg);
        step("controllers");
        std::printf("[gfx] backend %s, msaa %d, aniso %d, vsync %d, window %dx%d\n", gfx.backend.c_str(), gfx.msaa, gfx.aniso,
                    int(gfx.vsync), gfx.width, gfx.height);
        // Windowed start: centered on the primary display, or on the display PM_DISPLAY names
        // ("secondary" = the first non-primary display, or a 1-based index into SDL's display list).
        // Test runs use it to keep game windows off the main monitor. Unknown or missing display: primary.
        SDL_DisplayID target = 0;
        if (const char* want = std::getenv("PM_DISPLAY"))
        {
            int count = 0;
            if (SDL_DisplayID* displays = SDL_GetDisplays(&count))
            {
                if (!std::strcmp(want, "secondary"))
                {
                    const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
                    for (int i = 0; i < count && !target; i++)
                        if (displays[i] != primary)
                            target = displays[i];
                }
                else if (int n = std::atoi(want); n >= 1 && n <= count)
                    target = displays[n - 1];
                SDL_free(displays);
            }
        }
        int windows = 0;
        if (SDL_Window** list = SDL_GetWindows(&windows))
        {
            if (windows > 0 && !cfg.startFullscreen)
            {
                const int pos = target ? int(SDL_WINDOWPOS_CENTERED_DISPLAY(target)) : int(SDL_WINDOWPOS_CENTERED);
                SDL_SetWindowPosition(list[0], pos, pos);
                if (target)
                    std::printf("[gfx] window on display %u (PM_DISPLAY=%s)\n", unsigned(target), std::getenv("PM_DISPLAY"));
            }
            SDL_free(list);
        }
#ifdef _WIN32
        // Crisp title-bar/taskbar icons: let Windows pick the matching size from the exe's .ico
        // (SDL only has the single 128 px RGBA image and scales it down).
        if (HWND hwnd = FindWindowA(nullptr, "Project Nexus"))
        {
            HINSTANCE inst = GetModuleHandleA(nullptr);
            auto load = [&](int cx, int cy) { return (HICON)LoadImageA(inst, MAKEINTRESOURCEA(1), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR); };
            if (HICON big = load(GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON)))
                SendMessageA(hwnd, WM_SETICON, ICON_BIG, (LPARAM)big);
            if (HICON small = load(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON)))
                SendMessageA(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)small);
        }
#endif
        aurora_update();
        step("first frame");
        aurora_begin_frame();
        WideFrame();
        step("ready");
        if (std::getenv("PM_GX_BLOCKING"))
        {
            PutAurora(0x0042); // GX_AURORA_SET_DRAWS_BLOCKING
            Put8(1);
        }
    }

    // Picture shape on a window wider than 16:9, once a frame. Menus stay 16:9: they keep parts parked at the sides.
    void WideFrame()
    {
        constexpr float k169 = 16.f / 9;
        const bool wide = wideMode == 1 && PmReadsInScene("scMelee", 0) >= 0;
        AuroraSetMaxAspect(wideMode == 2 ? 0.f : wide ? 32.f / 9 : k169);
        uint32_t w = 0, h = 0;
        AuroraGetRenderSize(&w, &h);
        wideK = wide && h && float(w) / float(h) > k169 * 1.01f ? k169 * float(h) / float(w) : 1.f;
    }

    void RequestCapture()
    {
        shotWanted = false;
        if (!out.empty()) // everything before the display copy must reach Aurora first
        {
            GXCallDisplayList(out.data(), uint32_t(out.size()));
            out.clear();
        }
        if (!shotStream)
            shotStream = AuroraReadbackCreateStream();
        shotKey = frameCount + 1;
        if (!AuroraReadbackCaptureColor(shotStream, shotKey, &shotW, &shotH))
            shotKey = 0;
    }

    // Top-down 32-bit BMP from BGRA pixels.
    void WriteBmp(const char* path, const uint8_t* bgra, uint32_t w, uint32_t h)
    {
        FILE* f = std::fopen(path, "wb");
        if (!f)
            return;
        uint32_t px = w * h * 4;
        uint8_t hdr[54] = { 'B', 'M' };
        auto put32 = [&](int o, uint32_t v) { for (int i = 0; i < 4; i++) hdr[o + i] = uint8_t(v >> (i * 8)); };
        put32(2, 54 + px); put32(10, 54); put32(14, 40); put32(18, w); put32(22, uint32_t(-int32_t(h)));
        hdr[26] = 1; hdr[28] = 32; put32(34, px);
        std::fwrite(hdr, 1, sizeof(hdr), f);
        std::fwrite(bgra, 1, px, f);
        std::fclose(f);
    }

#ifdef _WIN32
    // Debug: PM_WINDOW_SHOT=1 grabs the presented window (topmost for ~100 ms, then restored).
    void CaptureWindowTop(uint64_t frame)
    {
        // This process's own window (several instances share the title in netplay tests).
        struct Find { HWND hwnd = nullptr; } find;
        EnumWindows([](HWND w, LPARAM p) -> BOOL {
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            if (pid != GetCurrentProcessId() || !IsWindowVisible(w))
                return TRUE;
            reinterpret_cast<Find*>(p)->hwnd = w;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&find));
        HWND hwnd = find.hwnd;
        if (!hwnd)
            return;
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        Sleep(120);
        RECT r;
        GetClientRect(hwnd, &r);
        POINT org{ 0, 0 };
        ClientToScreen(hwnd, &org);
        int w = r.right, h = r.bottom;
        HDC sdc = GetDC(nullptr), mdc = CreateCompatibleDC(sdc);
        HBITMAP bmp = CreateCompatibleBitmap(sdc, w, h);
        HGDIOBJ old = SelectObject(mdc, bmp);
        BitBlt(mdc, 0, 0, w, h, sdc, org.x, org.y, SRCCOPY);
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        BITMAPINFOHEADER bi{ sizeof(bi), w, -h, 1, 32, BI_RGB };
        std::vector<uint8_t> px(size_t(w) * h * 4);
        GetDIBits(mdc, bmp, 0, h, px.data(), (BITMAPINFO*)&bi, DIB_RGB_COLORS);
        SelectObject(mdc, old); DeleteObject(bmp); DeleteDC(mdc); ReleaseDC(nullptr, sdc);
        char path[512];
        std::snprintf(path, sizeof(path), "%s/window_%06llu.bmp", shotDir, (unsigned long long)frame);
        WriteBmp(path, px.data(), uint32_t(w), uint32_t(h));
    }
#endif

    void PollCapture()
    {
        if (!shotKey || !shotW || !shotH)
            return;
        std::vector<uint8_t> rgba(size_t(shotW) * shotH * 4);
        AuroraReadbackDest d{ shotKey, rgba.data(), uint32_t(rgba.size()), 0 };
        if (!AuroraReadbackGet(shotStream, &d, 1) || !d.found)
            return;
        // RGBA8 -> top-down 32-bit BMP (BGRA)
        for (size_t i = 0; i < rgba.size(); i += 4)
            std::swap(rgba[i], rgba[i + 2]);
        char path[512];
        std::snprintf(path, sizeof(path), "%s/frame_%06llu.bmp", shotDir, (unsigned long long)shotKey);
        WriteBmp(path, rgba.data(), shotW, shotH);
        shotKey = 0;
    }

    uint32_t lastRenderMode = 0;
    void SyncRenderMode()
    {
        if (vi::renderMode == lastRenderMode || vi::renderMode == 0)
            return;
        lastRenderMode = vi::renderMode;
        // GXRenderModeObj, host layout (decomp/Aurora GXStruct.h)
        struct { uint32_t tv; uint16_t fbWidth, efbHeight, xfbHeight, xOrg, yOrg, viWidth, viHeight; uint32_t xfbMode;
                 uint8_t field, aa, pattern[12][2], vfilter[7]; } rm{};
        uint32_t g = vi::renderMode;
        rm.tv = mem::Read32(g);
        rm.fbWidth = mem::Read16(g + 4); rm.efbHeight = mem::Read16(g + 6); rm.xfbHeight = mem::Read16(g + 8);
        rm.xOrg = mem::Read16(g + 0xA); rm.yOrg = mem::Read16(g + 0xC); rm.viWidth = mem::Read16(g + 0xE); rm.viHeight = mem::Read16(g + 0x10);
        rm.xfbMode = mem::Read32(g + 0x14);
        rm.field = mem::base[g + 0x18]; rm.aa = mem::base[g + 0x19];
        std::memcpy(rm.pattern, mem::Host(g + 0x1A), 24);
        std::memcpy(rm.vfilter, mem::Host(g + 0x32), 7);
        VIConfigure(&rm);
        std::printf("[gx] render mode %ux%u efb, xfb %u\n", rm.fbWidth, rm.efbHeight, rm.xfbHeight);
    }
}

namespace online { void Draw(); }
namespace gxbridge
{
    bool enabled = std::getenv("PM_NO_GPU") == nullptr;

    // Translate and submit everything the guest has written so far.
    void Submit()
    {
        if (!enabled || failed)
        {
            gxfifo::gpu.clear();
            return;
        }
        if (!initialized)
            Init();
        SyncRenderMode();
        size_t used = Translate(gxfifo::gpu.data(), gxfifo::gpu.size(), 0);
        gxfifo::gpu.erase(gxfifo::gpu.begin(), gxfifo::gpu.begin() + used);
        if (!out.empty())
        {
            GXCallDisplayList(out.data(), uint32_t(out.size()));
            out.clear();
        }
    }

    // A display copy finished a frame: present it and start the next one.
    void Present()
    {
        if (!enabled || failed)
            return;
        Submit();
        online::Draw(); // in-game Online menu overlay (ImGui frame is open here)
        controls::Draw(); // F1: in-game Controls window (controls_overlay.cpp)
        settings_menu::Draw(); // F10 / L3+R3: in-game Settings (settings_overlay.cpp)
        aurora_end_frame();
        frameCount++;
        // Hitches, for the log: frames that took over 34 ms (two retraces) and the longest since the last line.
        static uint64_t lastFrameNs = 0, longestNs = 0, slowFrames = 0;
        const uint64_t nowNs = SDL_GetTicksNS();
        if (lastFrameNs)
        {
            longestNs = std::max(longestNs, nowNs - lastFrameNs);
            slowFrames += nowNs - lastFrameNs > 34'000'000;
        }
        lastFrameNs = nowNs;
        traceGx = frameCount == traceFrame;
        if (frameCount % 600 == 0)
        {
            // pipelines: built so far / still queued (the seeded cache's background warmup included)
            const AuroraStats* st = aurora_get_stats();
            std::printf("[gx] frame %llu draws rendered %llu no-pipeline %llu pipelines %u queued %u slow frames %llu longest %llu ms\n", (unsigned long long)frameCount,
                        (unsigned long long)pm_aurora_draws(0), (unsigned long long)pm_aurora_draws(1), st ? st->createdPipelines : 0u,
                        st ? st->queuedPipelines : 0u, (unsigned long long)slowFrames, (unsigned long long)(longestNs / 1'000'000));
            slowFrames = longestNs = 0;
        }
        if (traceGx)
            std::fprintf(stderr, "[gx] trace frame %llu: linked=%d cpu %08X gp %08X\n", (unsigned long long)frameCount, int(gxfifo::linked), gxfifo::cpuBase, gxfifo::gpObj);
        if (shotDir)
        {
            PollCapture();
#ifdef _WIN32
            if (std::getenv("PM_WINDOW_SHOT") && shotEvery > 0 && frameCount % shotEvery == 0)
                CaptureWindowTop(frameCount);
#endif
            if (shotEvery > 0 && (frameCount + 1) % shotEvery == 0 && !shotKey)
                shotWanted = true; // capture the next frame's EFB before its display copy
        }
        if (frameCount % 120 == 0)
            LogJoysticks();
        for (const AuroraEvent* e = aurora_update(); e && e->type != AURORA_NONE; ++e)
            if (e->type == AURORA_EXIT)
            {
                std::printf("[gx] window closed\n");
                std::fflush(stdout);
                // aurora_shutdown stops its pipeline cache writer thread (and saves the cache); without it the
                // thread is still joinable when static destructors run -> std::terminate -> abort, exit code 5.
                aurora_shutdown();
                std::fflush(stdout);
                std::_Exit(0);
            }
        aurora_begin_frame();
        WideFrame();
    }

    // A frame with no new guest drawing (the online overlay only), for host-side waits on the main thread
    // (net session MatchSetup waiting for the other player): the window keeps presenting and taking events.
    void PresentIdle()
    {
        if (!enabled || failed || !initialized)
            return;
        online::Draw();
        controls::Draw(); // F1: in-game Controls window (controls_overlay.cpp)
        settings_menu::Draw(); // F10 / L3+R3: in-game Settings (settings_overlay.cpp)
        aurora_end_frame();
        for (const AuroraEvent* e = aurora_update(); e && e->type != AURORA_NONE; ++e)
            if (e->type == AURORA_EXIT)
            {
                // As in Present: std::exit alone ran static destructors with Aurora's pipeline cache writer
                // thread still joinable -> std::terminate -> abort (closing the window while waiting for a peer).
                std::printf("[gx] window closed\n");
                std::fflush(stdout);
                aurora_shutdown();
                std::fflush(stdout);
                std::_Exit(0);
            }
        aurora_begin_frame();
        WideFrame();
    }

    uint64_t Frames() { return frameCount; }
    void SetWide(int mode) { wideMode = mode; }
    bool Ready() { return enabled && initialized && !failed; } // Aurora (and its SDL input) is up
}
