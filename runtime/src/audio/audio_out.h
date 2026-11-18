#pragma once
#include <cstddef>
#include <cstdint>

// Host audio sink: 32 kHz stereo s16, the AI output rate. Platform backends implement it.
namespace audio_out
{
    constexpr size_t CUSHION_FRAMES = 1280;           // 40 ms at 32 kHz: silence queued at open, kept queued (scheduler.cpp)
    bool Init();                                      // opens the device (PM_NO_AUDIO=1 disables)
    void Submit(const int16_t* frames, size_t count); // interleaved L,R
    size_t QueuedFrames();                            // frames written but not yet played
    bool Open();                                      // a device is playing (false: silent/PM_NO_AUDIO)
    bool Cushion();                                   // keep CUSHION_FRAMES queued (PM_AUDIO_NO_CUSHION=1: off, A/B tests)
    void Shutdown();
}
