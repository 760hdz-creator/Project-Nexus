// Audio hardware layer (AI DMA + DSP mailbox) stubbed so the AX library initializes.
// TODO(audio): DSP-level HLE: every AX frame run the AX command list (voice PBs in RAM),
// mix to 32 kHz stereo, output via SDL3, and fire __AXOutAiCallback / __AXDSPDoneCallback.
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"

namespace audio
{
    uint32_t aiDmaCallback = 0;
    uint32_t dmaStart = 0, dmaLength = 0;
}

#define HLE_RETURN(name, value) HLE(name) { ctx.r3.s64 = (value); }

HLE_RETURN(AIInit, 0)
HLE_RETURN(__AI_SRC_INIT, 0)
HLE_RETURN(__AIClockInit, 0)
HLE(AIRegisterDMACallback) { uint32_t old = audio::aiDmaCallback; audio::aiDmaCallback = ctx.r3.u32; ctx.r3.u64 = old; }
HLE(AIInitDMA) { audio::dmaStart = ctx.r3.u32; audio::dmaLength = ctx.r4.u32; }
HLE_RETURN(AIStartDMA, 0)
HLE_RETURN(AIStopDMA, 0)
HLE(AIGetDMABytesLeft) { ctx.r3.u64 = 0; }
HLE(AIGetDMAStartAddr) { ctx.r3.u64 = audio::dmaStart; }
HLE(AIGetDMALength) { ctx.r3.u64 = audio::dmaLength; }

HLE_RETURN(DSPInit, 0)
HLE_RETURN(DSPCheckInit, 1)
HLE_RETURN(DSPCheckMailToDSP, 0)
HLE_RETURN(DSPCheckMailFromDSP, 0)
HLE_RETURN(DSPReadMailFromDSP, 0)
HLE_RETURN(DSPSendMailToDSP, 0)
HLE_RETURN(DSPAssertTask, 0)
HLE(DSPAddTask) {} // returns the task pointer (r3) unchanged
HLE_RETURN(__AXOutInitDSP, 0)
