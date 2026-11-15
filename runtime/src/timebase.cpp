// Guest timebase for mftb: the Wii's 60.75 MHz (bus clock 243 MHz / 4), from the host steady clock.
// Rollback (net/rollback.cpp) switches it to frame-driven time: start + frame * one retrace + a small step
// per read (guest spin-waits on the timebase still advance), so a re-simulated frame reads the same times.
#include <chrono>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include "memory.h"

namespace
{
constexpr uint64_t TB_HZ = 60750000;
constexpr uint64_t TB_PER_FRAME = 1013514; // 60.75 MHz / 59.94 Hz
constexpr uint64_t TB_PER_READ = 64;       // ~1 us
bool g_frameMode = false;
uint64_t g_frameBase = 0, g_frameNow = 0;
std::unordered_map<uint32_t, uint64_t> g_threadReads; // reads this frame, per guest thread
uint32_t g_retraceOffset = 0;
int64_t g_wallOffset = 0;      // wall time after frame mode ends continues from the last frame time
uint32_t g_firstFrame = 0;
bool g_baseSet = false;

uint64_t WallTimebase()
{
    using clock = std::chrono::steady_clock;
    static const clock::time_point start = clock::now();
    uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start).count());
    return (ns / 1000000000) * TB_HZ + (ns % 1000000000) * TB_HZ / 1000000000;
}
} // namespace

namespace timebase { bool g_inInterrupt = false; uint32_t g_frozenThread = 0; }

extern "C" uint64_t PpcGuestTimebase()
{
    if (g_frameMode)
    {
        // Interrupt work (scheduler Pump: retrace callbacks, alarms, audio) runs at wall-clock points, so its
        // reads must not move the step the main thread sees.
        if (timebase::g_inInterrupt)
            return g_frameNow;
        // Per guest thread (OS current thread word 0x800000E4): threads woken at wall-clock points must not
        // shift the main thread's sequence.
        uint32_t t;
        std::memcpy(&t, mem::Host(0x800000E4u), 4);
        t = __builtin_bswap32(t);
        // Render-pacing code (fn_80023AE4, skipped in re-simulated frames) must not move the sequence either.
        if (t == timebase::g_frozenThread)
            return g_frameNow + g_threadReads[t] * TB_PER_READ;
        return g_frameNow + ++g_threadReads[t] * TB_PER_READ;
    }
    return uint64_t(int64_t(WallTimebase()) + g_wallOffset);
}

namespace vi { extern uint32_t retraceCount; }

namespace timebase
{
// VIGetRetraceCount: the host count minus an offset that a rollback rewind moves back (guest code polls it
// for pacing, so it keeps ticking with real retraces; a rewind puts it back to the target frame's value).
uint32_t GuestRetraceCount()
{
    return vi::retraceCount - g_retraceOffset;
}

void SetGuestRetraceCount(uint32_t value)
{
    g_retraceOffset = vi::retraceCount - value;
}

// A session's time: `base` at frame `frame` (the host's time base, so both peers read the same times).
void SetBase(uint64_t base, uint32_t frame)
{
    g_frameMode = false;
    g_baseSet = true;
    g_frameBase = base;
    g_firstFrame = frame;
}

// Back to wall time, continuing from the current frame time (never backwards).
void EndFrameMode()
{
    if (!g_frameMode)
        return;
    const uint64_t now = g_frameNow + TB_PER_FRAME;
    g_frameMode = false;
    g_baseSet = false;
    g_wallOffset = int64_t(now) - int64_t(WallTimebase());
}

uint64_t ThreadReads(uint32_t thread)
{
    auto it = g_threadReads.find(thread);
    return it == g_threadReads.end() ? 0 : it->second;
}

// Frame `frame` starts: guest time = time at the first call + (frame - first frame) retraces.
uint64_t g_frameSerial = 0; // SetFrame calls (the scheduler watches whether frames are running)
uint64_t FrameSerial() { return g_frameSerial; }

void SetFrame(uint32_t frame)
{
    ++g_frameSerial;
    if (!g_frameMode)
    {
        g_frameMode = true;
        if (!g_baseSet)
        {
            g_frameBase = uint64_t(int64_t(WallTimebase()) + g_wallOffset);
            g_firstFrame = frame;
        }
    }
    g_frameNow = g_frameBase + uint64_t(int64_t(frame) - int64_t(g_firstFrame)) * TB_PER_FRAME;
    g_threadReads.clear();
}
} // namespace timebase
