#pragma once
#include <cstdint>

// Live online-session numbers for the in-game readout (net/online_overlay.cpp).
namespace session
{
struct Stats
{
    bool running = false;
    bool spectating = false;
    double pingMs = -1;      // smoothed round trip, -1 unknown
    int delay = 0;           // input delay in frames
    double skew = 0;         // frames we run ahead of the peer (time sync slows the side ahead)
    uint32_t rollbacks = 0, rolledFrames = 0, maxRollback = 0, stalls = 0;
    double rollbacksPerSec = 0;
    bool desync = false;     // the last two checkpoints differed
    uint32_t frame = 0;
};
Stats GetStats();
}
