// Guest memory map on Linux/POSIX (same layout as memory_win.cpp): one 4 GB PROT_NONE reservation,
// MEM1/MEM2 as memfd shared mappings mapped twice (cached + uncached mirror), other regions private
// anonymous. Untouched space stays PROT_NONE, so stray guest accesses fault.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <sys/mman.h>
#include <unistd.h>
#include "memory.h"

namespace mem
{
    uint8_t* base = nullptr;

    static bool MapAt(uint32_t guest, uint32_t size, int flags, int fd)
    {
        void* p = mmap(base + guest, size, PROT_READ | PROT_WRITE, flags | MAP_FIXED, fd, 0);
        if (p != base + guest)
        {
            std::fprintf(stderr, "mem: map %08X+%X failed (%s)\n", guest, size, std::strerror(errno));
            return false;
        }
        return true;
    }

    static bool Commit(uint32_t guest, uint32_t size) { return MapAt(guest, size, MAP_PRIVATE | MAP_ANONYMOUS, -1); }

    static bool MirroredRam(const char* name, uint32_t cached, uint32_t uncached, uint32_t size)
    {
        const int fd = memfd_create(name, MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, size) != 0)
        {
            std::fprintf(stderr, "mem: memfd %s failed (%s)\n", name, std::strerror(errno));
            if (fd >= 0)
                close(fd);
            return false;
        }
        const bool ok = MapAt(cached, size, MAP_SHARED, fd) && MapAt(uncached, size, MAP_SHARED, fd);
        close(fd); // mappings keep it alive
        return ok;
    }

    bool Init(uint32_t funcTableSize)
    {
        void* p = mmap(nullptr, 0x100000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED)
            return false;
        base = (uint8_t*)p;

        funcTableSize = (funcTableSize + 0xFFFF) & ~0xFFFFu;
        bool ok = MirroredRam("mem1", MEM1_BASE, MEM1_MIRROR, MEM1_SIZE)
            && MirroredRam("mem2", MEM2_BASE, MEM2_MIRROR, MEM2_SIZE)
            && Commit(HOMES_BASE, HOMES_SIZE)
            && Commit(FUNC_TABLE_BASE, funcTableSize)
            && Commit(LOCKED_CACHE, LOCKED_CACHE_SIZE)
            && Commit(SCRATCH_BASE, SCRATCH_SIZE)
            // Hardware register window as plain RAM (see memory_win.cpp).
            && Commit(0xCC000000, 0x02000000);
        // WGPIPE page read-only: a store that missed the recompiler's PpcWgpipeWrite* routing faults.
        return ok && Protect(0xCC008000, 0x1000, false);
    }

    // Guest 0x00000000-0x017FFFFF stays PROT_NONE (reservation); a read fault makes the page read-only zero.
    bool LowZeroRead(uintptr_t hostAddr)
    {
        static const bool off = std::getenv("PM_LOW_READ_FAULT") != nullptr;
        if (off || !base || hostAddr < uintptr_t(base) || hostAddr >= uintptr_t(base) + LOW_ZERO_SIZE)
            return false;
        return mprotect((void*)(hostAddr & ~uintptr_t(0xFFF)), 0x1000, PROT_READ) == 0;
    }

    bool Protect(uint32_t guest, uint32_t size, bool writable)
    {
        return mprotect(base + guest, size, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
    }
}
