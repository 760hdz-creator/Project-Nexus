// Standalone Aurora draw test (no game, no runtime): draws a green quad over a blue clear and
// reads back two EFB points. Splits "Aurora draws nothing in this build/config" from
// "the bytes the GX bridge emits draw nothing".
//   aurora_quad api      Aurora's GX API after GXInit
//   aurora_quad raw      raw FIFO bytes via GXCallDisplayList, no GXInit (like the runtime)
//   aurora_quad rawinit  raw bytes after GXInit
#include <aurora/aurora.h>
#include <aurora/event.h>
#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>
extern "C" void VIConfigure(const GXRenderModeObj* rm);
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>

static std::vector<uint8_t> out;
static void Put8(uint8_t v) { out.push_back(v); }
static void Put16(uint16_t v) { Put8(uint8_t(v >> 8)); Put8(uint8_t(v)); }
static void Put32(uint32_t v) { Put16(uint16_t(v >> 16)); Put16(uint16_t(v)); }
static void PutBP(uint32_t v) { Put8(0x61); Put32(v); }
static uint32_t fl(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
static void xf(uint16_t addr, std::initializer_list<uint32_t> words)
{
    Put8(0x10); Put32((uint32_t(words.size() - 1) << 16) | addr);
    for (uint32_t w : words) Put32(w);
}
static void cp(uint8_t a, uint32_t v) { Put8(0x08); Put8(a); Put32(v); }

static void DrawRaw()
{
    out.clear();
    PutBP(0x00000010);
    xf(0x1009, { 1 }); xf(0x103F, { 0 });
    xf(0x100E, { std::getenv("Q_CH") ? 0x441u : 1u }); xf(0x1010, { std::getenv("Q_CH") ? 0x441u : 1u });
    PutBP(0xC008FFFA); PutBP(0xC108FFD0);
    PutBP(0x2800003F);
    PutBP(0xF6000004); PutBP(0xF700000E);
    PutBP(std::getenv("Q_CM0") ? 0x4100011C : 0x41000018); PutBP(std::getenv("Q_Z") ? 0x4000000E : 0x40000000); PutBP(0xF33F0000); PutBP(0x42000000);
    PutBP(0x20156156); PutBP(0x213D5335); PutBP(0x5902ACAB);
    xf(0x101A, { fl(320), fl(-240), fl(16777215), fl(662), fl(582), fl(16777215) });
    xf(0x1020, { fl(2.f / 640), fl(-1), fl(-1.f / 240), fl(1), fl(-1), fl(-1), 1 });
    xf(0x0000, { fl(1), 0, 0, 0, 0, fl(1), 0, 0, 0, 0, fl(1), 0 });
    cp(0x30, 0x3CF3CF00); xf(0x1018, { 0x3CF3CF00 });
    cp(0x50, 0x2200); cp(0x60, 0); xf(0x1008, { 1 });
    cp(0x77, 0x40016009); cp(0x87, 0x80000000); cp(0x97, 0);
    Put8(0x87); Put16(4);
    const float q[4][2] = { { 400, 300 }, { 600, 300 }, { 600, 450 }, { 400, 450 } };
    for (auto& p : q) { Put32(fl(p[0])); Put32(fl(p[1])); Put32(fl(-0.5f)); Put32(0x00FF00FF); }
    GXCallDisplayList(out.data(), uint32_t(out.size()));
}

static void DrawApi()
{
    GXSetViewport(0, 0, 640, 480, 0, 1);
    GXSetScissor(0, 0, 640, 480);
    float p[4][4];
    std::memset(p, 0, sizeof(p));
    p[0][0] = 2.f / 640; p[0][3] = -1; p[1][1] = -2.f / 480; p[1][3] = 1; p[2][2] = -1; p[2][3] = -1; p[3][3] = 1;
    GXSetProjection(p, GX_ORTHOGRAPHIC);
    float id[3][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
    GXLoadPosMtxImm(id, GX_PNMTX0);
    GXSetCurrentMtx(GX_PNMTX0);
    GXClearVtxDesc();
    GXSetVtxDesc(GX_VA_POS, GX_DIRECT);
    GXSetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    GXSetNumChans(1);
    GXSetChanCtrl(GX_COLOR0A0, GX_FALSE, GX_SRC_VTX, GX_SRC_VTX, 0, GX_DF_NONE, GX_AF_NONE);
    GXSetNumTexGens(0);
    GXSetNumTevStages(1);
    GXSetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD_NULL, GX_TEXMAP_NULL, GX_COLOR0A0);
    GXSetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
    GXSetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    GXSetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
    GXSetCullMode(GX_CULL_NONE);
    GXBegin(GX_QUADS, GX_VTXFMT0, 4);
    const float q[4][2] = { { 400, 300 }, { 600, 300 }, { 600, 450 }, { 400, 450 } };
    for (auto& v : q)
    {
        GXPosition3f32(v[0], v[1], -0.5f);
        GXColor4u8(0, 255, 0, 255);
    }
    GXEnd();
}

static LONG WINAPI Crash(EXCEPTION_POINTERS* ep)
{
    void* a = ep->ExceptionRecord->ExceptionAddress;
    HMODULE m = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m);
    char name[MAX_PATH] = "?";
    if (m) GetModuleFileNameA(m, name, MAX_PATH);
    HANDLE proc = GetCurrentProcess();
    SymInitialize(proc, nullptr, TRUE);
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
    auto* si = (SYMBOL_INFO*)buf; si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
    DWORD64 disp = 0;
    const char* sym = SymFromAddr(proc, (DWORD64)a, &disp, si) ? si->Name : "?";
    std::fprintf(stderr, "CRASH %08lX at %p %s+%llx (%s+0x%llx) addr %p\n", ep->ExceptionRecord->ExceptionCode, a, name,
        (unsigned long long)((char*)a - (char*)m), sym, (unsigned long long)disp, (void*)ep->ExceptionRecord->ExceptionInformation[1]);
    std::fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char** argv)
{
    SetUnhandledExceptionFilter(Crash);
    const char* mode = argc > 1 ? argv[1] : "api";
    AuroraConfig cfg{};
    cfg.appName = "aurora_quad";
    cfg.emulateXfb = true;
    cfg.gxProcessingMode = GX_PROCESSING_INLINE;
    cfg.windowWidth = 1280;
    cfg.windowHeight = 720;
    cfg.logLevel = std::getenv("PM_AURORA_DEBUG") ? LOG_DEBUG : LOG_WARNING;
    cfg.logCallback = [](AuroraLogLevel level, const char* module, const char* msg, unsigned int len) {
        std::fprintf(stderr, "[aurora %d %s] %.*s\n", int(level), module, int(len), msg);
        if (level == LOG_FATAL)
            std::abort();
    };
    char arg0[] = "aurora_quad";
    char* av[] = { arg0, nullptr };
    aurora_initialize(1, av, &cfg);
    static uint8_t fifo[256 * 1024];
    bool init = std::strcmp(mode, "raw") != 0;
    if (init)
        GXInit(fifo, sizeof(fifo));
    VIConfigure(&GXNtsc480IntDf);
    AuroraSetDrawsBlocking(true);
    static uint8_t xfb[640 * 480 * 2];
    AuroraReadbackStream rs = AuroraReadbackCreateStream();
    int rc = 1;
    for (int frame = 0; frame < 120; frame++)
    {
        for (const AuroraEvent* e = aurora_update(); e && e->type != AURORA_NONE; ++e)
            if (e->type == AURORA_EXIT)
                frame = 1000;
        if (!aurora_begin_frame())
            continue;
        GXSetCopyClear({ 0, 0, 100, 255 }, GX_MAX_Z24);
        GXSetDispCopySrc(0, 0, 640, 480);
        GXSetDispCopyDst(640, 480);
        if (frame == 0 && std::strcmp(mode, "dump") == 0)
        {
            static uint8_t dl[8192];
            GXBeginDisplayList(dl, sizeof(dl));
            DrawApi();
            uint32_t n = GXEndDisplayList();
            FILE* f = std::fopen("api_dl.bin", "wb"); std::fwrite(dl, 1, n, f); std::fclose(f);
            out.clear(); DrawRaw();
            f = std::fopen("raw_dl.bin", "wb"); std::fwrite(out.data(), 1, out.size(), f); std::fclose(f);
            std::printf("dumped api %u raw %zu\n", n, out.size());
            break;
        }
        if (std::strcmp(mode, "api") == 0)
            DrawApi();
        else if (std::strcmp(mode, "replay") == 0)
        {
            static std::vector<uint8_t> rep;
            if (rep.empty()) { FILE* f = std::fopen(std::getenv("Q_FILE") ? std::getenv("Q_FILE") : "api_dl.bin", "rb"); uint8_t b[4096]; size_t n = std::fread(b, 1, sizeof(b), f); std::fclose(f); rep.assign(b, b + n); }
            GXCallDisplayList(rep.data(), uint32_t(rep.size()));
        }
        else
            DrawRaw();
        uint32_t px[2] = {};
        AuroraReadbackDest d[2] = { { 0, &px[0], 4 }, { 1, &px[1], 4 } };
        if (AuroraReadbackGet(rs, d, 2) && d[0].found && frame > 60)
        {
            std::printf("frame %d quad %08X bg %08X\n", frame, px[0], px[1]);
            rc = (px[0] != px[1]) ? 0 : 2;
            frame = 1000;
        }
        const AuroraReadbackPeekRequest pk[2] = { { 0, AURORA_READBACK_PEEK_ARGB, 500, 375 }, { 1, AURORA_READBACK_PEEK_ARGB, 50, 50 } };
        AuroraReadbackCapturePeeks(rs, pk, 2);
        GXCopyDisp(xfb, GX_TRUE);
        aurora_end_frame();
    }
    std::printf("%s: %s\n", mode, rc == 0 ? "QUAD VISIBLE" : rc == 2 ? "QUAD INVISIBLE" : "NO READBACK");
    aurora_shutdown();
    return rc;
}
