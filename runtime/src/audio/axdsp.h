#pragma once
#include <cstdint>

// Host implementation of the Wii AX DSP ucode (the program the SDK uploads with __AXOutInitDSP).
// The guest AX library is unmodified: it builds a command list every 3 ms frame, mails its
// address to the "DSP", and we run that list here against guest memory (PBs, aux buffers,
// output buffers). Written from the SDK structures in decomp OpenRVL AXPB.h / AXCL.c.
namespace axdsp
{
    constexpr int FRAME_SAMPLES = 96; // 3 ms at 32 kHz

    // Execute one command list. Writes 96 stereo frames (interleaved L,R) to `out`
    // when the list contains an OUTPUT command; returns false if it did not.
    bool RunCommandList(uint32_t listAddr, int16_t* out);

    // Volume mixer (launcher Settings): Q15 gains for music (voices reading nw4r's stream buffer pool,
    // [strmLo, strmHi) in guest addresses; 0 = unknown) and all other voices. Applied to the main mix
    // only: aux sends feed guest reverb state, which must stay identical between online players.
    // masterGain scales the speaker copy before it is clamped to 16 bits (no clipping left at low volume).
    extern int32_t musicGain, sfxGain, masterGain;
    extern uint32_t strmLo, strmHi;
    extern uint32_t musicVoices, otherVoices; // debug counters (PM_MIX_LOG)
    extern uint32_t walkedPeak, running, runningPeak;               // PM_AX_DROPLOG: most PBs in one command list
}
