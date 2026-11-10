#pragma once
#include <cstddef>
#include <cstdint>

// Host audio sink: 32 kHz stereo s16, the AI output rate. Platform backends implement it.
namespace audio_out
{
    bool Init();                                      // opens the device (PM_NO_AUDIO=1 disables)
    void Submit(const int16_t* frames, size_t count); // interleaved L,R
    size_t QueuedFrames();                            // frames written but not yet played
    void Shutdown();
}
