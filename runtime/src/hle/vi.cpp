// Video Interface: 60 Hz retrace from the host clock, retrace callbacks, frame buffer tracking.
// Real output goes through GX/Aurora; VI registers are never touched.
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../guest_call.h"
#include "../scheduler.h"
#include "../memory.h"
#include "gecko.h"

namespace vi
{
    uint32_t retraceCount = 0;
    uint32_t preCallback = 0, postCallback = 0;
    uint32_t nextFrameBuffer = 0, renderMode = 0;
    bool black = true;
}

HLE_DECLARE_ORIG(OSSleepThread);

// Block only the calling guest thread until the next retrace (scheduler wakes the queue).
HLE(VIWaitForRetrace)
{
    ctx.r3.u64 = sched::RetraceQueue();
    HLE_ORIG(OSSleepThread)(ctx, base);
}

HLE(VISetPreRetraceCallback) { uint32_t old = vi::preCallback; vi::preCallback = ctx.r3.u32; ctx.r3.u64 = old; }
HLE(VISetPostRetraceCallback) { uint32_t old = vi::postCallback; vi::postCallback = ctx.r3.u32; ctx.r3.u64 = old; }
namespace timebase { uint32_t GuestRetraceCount(); }
HLE(VIGetRetraceCount) { ctx.r3.u64 = timebase::GuestRetraceCount(); }
HLE(VISetNextFrameBuffer) { vi::nextFrameBuffer = ctx.r3.u32; gecko::OnRetraceHookSlot(); }
HLE(VIConfigure) { vi::renderMode = ctx.r3.u32; }
HLE(VISetBlack) { vi::black = ctx.r3.u32 != 0; }
HLE(VIGetCurrentLine) { ctx.r3.u64 = 0; }
HLE(VIGetTvFormat) { ctx.r3.u64 = 0; }   // VI_NTSC
HLE(VIGetScanMode) { ctx.r3.u64 = 0; }   // interlaced (VI_INTERLACE)
HLE(VIGetDTVStatus) { ctx.r3.u64 = 0; }

#define HLE_NOP(name) HLE(name) { ctx.r3.u64 = 0; }
HLE_NOP(VIInit)
HLE_NOP(__VIInit)
HLE_NOP(VIConfigurePan)
HLE_NOP(VIFlush)
HLE_NOP(VIEnableDimming)
HLE_NOP(VISetTimeToDimming)
HLE_NOP(VIResetDimmingCount)
HLE_NOP(__VIResetRFIdle)
HLE_NOP(__VISetGamma)
HLE_NOP(__VISetGammaImm)
HLE_NOP(__VISetTrapFilter)
HLE_NOP(__VISetRGBOverDrive)
HLE_NOP(VISetRGBModeImm)
HLE_NOP(__VISetRGBModeImm)
HLE_NOP(__VISetCGMS)
HLE_NOP(__VISetWSS)
HLE_NOP(__VISetClosedCaption)
HLE_NOP(__VISetMacrovision)
HLE_NOP(__VISetYUVSEL)
HLE_NOP(__VISetFilter4EURGB60)
HLE_NOP(__VISetRevolutionModeSimple)
HLE_NOP(__VISendI2CData)
