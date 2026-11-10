// Guest timebase for mftb: the Wii's 60.75 MHz (bus clock 243 MHz / 4), from the host steady clock.
#include <chrono>
#include <cstdint>

extern "C" uint64_t PpcGuestTimebase()
{
    using clock = std::chrono::steady_clock;
    static const clock::time_point start = clock::now();
    uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start).count());
    constexpr uint64_t TB_HZ = 60750000;
    return (ns / 1000000000) * TB_HZ + (ns % 1000000000) * TB_HZ / 1000000000;
}
