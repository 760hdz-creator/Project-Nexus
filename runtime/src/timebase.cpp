// Guest timebase for mftb: the Wii's 60.75 MHz (bus clock 243 MHz / 4), from the host QPC.
#include <cstdint>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern "C" uint64_t PpcGuestTimebase()
{
    static LARGE_INTEGER freq, start;
    if (freq.QuadPart == 0)
    {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    uint64_t ticks = uint64_t(now.QuadPart - start.QuadPart);
    constexpr uint64_t TB_HZ = 60750000;
    return (ticks / freq.QuadPart) * TB_HZ + (ticks % freq.QuadPart) * TB_HZ / freq.QuadPart;
}
