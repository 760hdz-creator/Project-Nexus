// GX command FIFO. The guest GX SDK runs unmodified and writes commands through the write-gather
// pipe (0xCC008000); the recompiler routes those stores here (PPC_MM_STORE_* -> PpcWgpipeWrite*).
//
// CPU FIFO emulation: bytes go to the current CPU FIFO (GXSetCPUFifo). In immediate mode the CPU
// FIFO is the GP FIFO and bytes stream to the GPU backend; while recording a display list
// (GXBeginDisplayList) they land in the list buffer in guest RAM, and GXGetCPUFifo reports the
// write pointer so GXEndDisplayList gets the right size.
// GPU events: GXSetDrawDone / GXSetDrawSync raise PE finish / token interrupts once the commands
// before them are consumed (now: at the next interrupt point).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../guest_call.h"
#include "../memory.h"
#include <chrono>
#include <cstdlib>
#include <thread>
#include "../scheduler.h"

namespace gxfifo
{
    // GXFifoObj (decomp GXInternal.h): base 0x0, end 0x4, size 0x8, hiWM 0xC, loWM 0x10,
    // readPtr 0x14, writePtr 0x18, count 0x1C, wrap 0x20
    uint32_t cpuObj = 0, gpObj = 0;
    uint32_t cpuBase = 0, cpuEnd = 0, cpuWptr = 0;
    bool cpuWrapped = false;
    bool linked = true;
    std::vector<uint8_t> gpu; // bytes for the GPU backend (consumed by the Aurora bridge)

    void LoadCpu(uint32_t obj)
    {
        cpuObj = obj;
        cpuBase = mem::Read32(obj + 0x0);
        cpuEnd = mem::Read32(obj + 0x4);
        cpuWptr = mem::Read32(obj + 0x18);
        cpuWrapped = false;
        linked = gpObj != 0 && mem::Read32(gpObj) == cpuBase;
    }

    inline void Put(uint8_t v)
    {
        if (linked)
        {
            gpu.push_back(v);
            return;
        }
        mem::Host(cpuWptr)[0] = v;
        if (++cpuWptr >= cpuEnd)
        {
            cpuWptr = cpuBase;
            cpuWrapped = true;
        }
    }

    constexpr uint32_t INTR_TABLE = 0x80003040, INTR_PE_TOKEN = 18, INTR_PE_FINISH = 19;
    constexpr uint32_t PE_TOKEN_REG = 0xCC00100E;

    void RaiseInterrupt(uint32_t intr)
    {
        uint32_t handler = mem::Read32(INTR_TABLE + intr * 4);
        // Handlers restore OSSetCurrentContext(context) on exit: pass the interrupted context.
        GuestCall(handler, { intr, mem::Read32(0x800000D4) });
    }
}

extern "C" void PpcWgpipeWrite8(uint8_t v) { gxfifo::Put(v); }
extern "C" void PpcWgpipeWrite16(uint16_t v) { gxfifo::Put(uint8_t(v >> 8)); gxfifo::Put(uint8_t(v)); }
extern "C" void PpcWgpipeWrite32(uint32_t v)
{
    gxfifo::Put(uint8_t(v >> 24)); gxfifo::Put(uint8_t(v >> 16));
    gxfifo::Put(uint8_t(v >> 8)); gxfifo::Put(uint8_t(v));
}

HLE_DECLARE_ORIG(GXSetCPUFifo);
HLE_DECLARE_ORIG(GXSetGPFifo);
HLE_DECLARE_ORIG(GXSetDrawDone);
HLE_DECLARE_ORIG(GXSetDrawSync);

HLE(GXSetCPUFifo)
{
    uint32_t obj = ctx.r3.u32;
    HLE_ORIG(GXSetCPUFifo)(ctx, base);
    gxfifo::LoadCpu(obj);
}

HLE(GXSetGPFifo)
{
    uint32_t obj = ctx.r3.u32;
    HLE_ORIG(GXSetGPFifo)(ctx, base);
    gxfifo::gpObj = obj;
    gxfifo::linked = gxfifo::cpuObj != 0 && mem::Read32(obj) == gxfifo::cpuBase;
}

// GXGetCPUFifo(GXFifoObj* out): current CPU FIFO with our write pointer.
HLE(GXGetCPUFifo)
{
    uint32_t out = ctx.r3.u32;
    if (gxfifo::cpuObj == 0)
        return;
    memmove(mem::Host(out), mem::Host(gxfifo::cpuObj), 0x24);
    mem::Write32(out + 0x18, gxfifo::cpuWptr);
    mem::Write32(out + 0x1C, gxfifo::cpuWptr - gxfifo::cpuBase);
    mem::Host(out + 0x20)[0] = gxfifo::cpuWrapped ? 1 : 0;
}

HLE(GXSetDrawDone)
{
    HLE_ORIG(GXSetDrawDone)(ctx, base);
    sched::Defer([] { gxfifo::RaiseInterrupt(gxfifo::INTR_PE_FINISH); });
}

HLE(GXSetDrawSync)
{
    uint16_t token = uint16_t(ctx.r3.u32);
    HLE_ORIG(GXSetDrawSync)(ctx, base);
    sched::Defer([token] {
        mem::Write16(gxfifo::PE_TOKEN_REG, token);
        gxfifo::RaiseInterrupt(gxfifo::INTR_PE_TOKEN);
    });
}

// GXDrawDone inlines the BP draw-done write; issue it via GXSetDrawDone and complete immediately
// (the finish handler sets the done flag and wakes the finish queue).
HLE(GXDrawDone)
{
    HLE_ORIG(GXSetDrawDone)(ctx, base);
    gxfifo::RaiseInterrupt(gxfifo::INTR_PE_FINISH);
}

namespace gxbridge { void Submit(); void Present(); }

HLE_DECLARE_ORIG(GXCopyDisp);

// The display copy ends a frame: hand everything to Aurora and present.
HLE(GXCopyDisp)
{
    HLE_ORIG(GXCopyDisp)(ctx, base);
    gxbridge::Present();
    // PM_FRAME_DELAY_MS=<n> (test): every frame n ms slower, like a slow present (scheduler PollStarved).
    static const int delayMs = std::getenv("PM_FRAME_DELAY_MS") ? std::atoi(std::getenv("PM_FRAME_DELAY_MS")) : 0;
    if (delayMs > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    sched::PollStarved();
}

// Recompiler hook: a bctrl returned with lr != call + 4 (see recompiler.cpp PPC_INST_BCTRL).
extern "C" void PpcLrMismatch(PPCContext& ctx, uint32_t site)
{
    static const bool log = std::getenv("PM_LR_LOG") != nullptr;
    if (log)
        std::printf("[lr] bctrl at %08X (ctr %08X) returned with lr %08X, r1 %08X\n", site, ctx.ctr.u32, uint32_t(ctx.lr), ctx.r1.u32);
}

// Recompiler hook: a runtime-patched code word (prelink toggles) holds an unknown version; the
// original runs. Logged once per site.
extern "C" void PpcToggleMiss(uint32_t site, uint32_t word)
{
    static std::vector<uint32_t> seen;
    for (uint32_t s : seen)
        if (s == site)
            return;
    seen.push_back(site);
    std::printf("[toggle] %08X holds unknown %08X (original runs)\n", site, word);
}
