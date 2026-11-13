// Audio hardware layer. AI DMA and the DSP mailbox are HLE'd; the AX ucode runs host side
// (audio/axdsp.cpp). The scheduler calls audio::RunFrame every 3 ms (one AX frame): that is the
// AI DMA interrupt, whose callback (__AXOutAiCallback) builds the next frame and mails the
// command list; we run the list immediately and then signal the DSP "resume" interrupt.
#include <cstdio>
#include <cstdlib>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../guest_call.h"
#include "../audio/axdsp.h"
#include "../audio/audio_out.h"

namespace audio
{
    uint32_t aiDmaCallback = 0;
    uint32_t dmaStart = 0, dmaLength = 0;
    bool dmaRunning = false;

    uint32_t pendingMail = 0;   // 0xBABExxxx header waiting for its list address
    uint32_t listToRun = 0;
    bool deviceOpen = false;
    uint64_t frames = 0;
    extern bool mute;

    void RunFrame()
    {
        if (!dmaRunning || !aiDmaCallback)
            return;
        if (!deviceOpen)
        {
            audio_out::Init();
            deviceOpen = true;
        }
        listToRun = 0;
        GuestCall(aiDmaCallback, {}); // __AXOutAiCallback -> __AXOutNewFrame -> mails the list
        int16_t out[axdsp::FRAME_SAMPLES * 2] = {};
        if (listToRun)
        {
            axdsp::RunCommandList(listToRun, out);
            GuestCall(HLE_ADDR(__AXDSPResumeCallback), { 0 }); // DSP finished: next frame may start
        }
        if (!mute)
            audio_out::Submit(out, axdsp::FRAME_SAMPLES);
        frames++;
    }

    // Rollback frame-locked mode (net/rollback.cpp RunSoundFrame): AX frames per game frame f, a pure function of
    // f (one AX frame = 96 samples at 32 kHz = 182250 ticks, one game frame = 1013514 ticks), so every peer and
    // every re-simulation runs the same AX frames at the same point. mute: re-simulated frames make no sound.
    bool mute = false;
    uint32_t TicksForFrame(uint32_t f)
    {
        return uint32_t((uint64_t(f) + 1) * 1013514u / 182250u - uint64_t(f) * 1013514u / 182250u);
    }
}

#define HLE_RETURN(name, value) HLE(name) { ctx.r3.s64 = (value); }

HLE_RETURN(AIInit, 0)
HLE_RETURN(__AI_SRC_INIT, 0)
HLE_RETURN(__AIClockInit, 0)
HLE(AIRegisterDMACallback) { uint32_t old = audio::aiDmaCallback; audio::aiDmaCallback = ctx.r3.u32; ctx.r3.u64 = old; }
HLE(AIInitDMA) { audio::dmaStart = ctx.r3.u32; audio::dmaLength = ctx.r4.u32; }
HLE(AIStartDMA) { audio::dmaRunning = true; }
HLE(AIStopDMA) { audio::dmaRunning = false; }
HLE(AIGetDMABytesLeft) { ctx.r3.u64 = 0; }
HLE(AIGetDMAStartAddr) { ctx.r3.u64 = audio::dmaStart; }
HLE(AIGetDMALength) { ctx.r3.u64 = audio::dmaLength; }

HLE_RETURN(DSPInit, 0)
HLE_RETURN(DSPCheckInit, 1)
HLE_RETURN(DSPCheckMailToDSP, 0)
HLE_RETURN(DSPCheckMailFromDSP, 0)
HLE_RETURN(DSPReadMailFromDSP, 0)
HLE(DSPSendMailToDSP)
{
    uint32_t mail = ctx.r3.u32;
    if ((mail >> 16) == 0xBABE)
        audio::pendingMail = mail;
    else if (audio::pendingMail)
    {
        audio::listToRun = mail;
        audio::pendingMail = 0;
    }
    ctx.r3.u64 = 0;
}
HLE_RETURN(DSPAssertTask, 0)
HLE(DSPAddTask) {} // returns the task pointer (r3) unchanged
HLE_RETURN(__AXOutInitDSP, 0)
