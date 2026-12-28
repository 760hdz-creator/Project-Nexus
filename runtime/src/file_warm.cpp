#include "file_warm.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace
{
    constexpr uint64_t kMaxFile = 64ull << 20;     // bigger ones are streamed (movies, sound archive)
    constexpr uint64_t kMaxTotal = 4096ull << 20;
    constexpr uint64_t kKeepFree = 3072ull << 20;  // stop when less memory than this is available

    uint64_t AvailableMemory()
    {
#ifdef _WIN32
        MEMORYSTATUSEX m{ sizeof(m) };
        return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys : 0;
#else
        std::ifstream f("/proc/meminfo");
        std::string key;
        uint64_t kb = 0;
        while (f >> key >> kb)
        {
            if (key == "MemAvailable:")
                return kb << 10;
            f.ignore(256, '\n');
        }
        return 0;
#endif
    }

    void IdlePriority()
    {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN); // lowest CPU and disk priority
#else
        const int tid = int(syscall(SYS_gettid));
        setpriority(PRIO_PROCESS, id_t(tid), 19);
        syscall(SYS_ioprio_set, 1 /* one thread */, tid, 3 << 13 /* idle class */);
#endif
    }

    void Run(std::vector<fs::path> files)
    {
        IdlePriority();
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<char> buf(1 << 20);
        uint64_t total = 0;
        size_t done = 0;
        const char* end = "done";
        for (const fs::path& p : files)
        {
            std::error_code ec;
            const uint64_t size = fs::file_size(p, ec);
            if (ec || size > kMaxFile)
                continue;
            if (done % 32 == 0 && AvailableMemory() < kKeepFree)
            {
                end = "stopped (little free memory)";
                break;
            }
            if (total + size > kMaxTotal)
            {
                end = "stopped (enough)";
                break;
            }
            std::ifstream f(p, std::ios::binary);
            while (f.read(buf.data(), std::streamsize(buf.size())) || f.gcount())
                total += uint64_t(f.gcount());
            done++;
        }
        // Also says how fast this PC's disk is (Collect logs).
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("[files] background read %s: %zu files, %llu MB in %.1f s\n", end, done, (unsigned long long)(total >> 20), s);
        std::fflush(stdout);
    }
}

void filewarm::Start(std::vector<fs::path> files)
{
    if (const char* e = std::getenv("PM_NO_WARM"); e && *e == '1')
        return;
    std::thread(Run, std::move(files)).detach(); // the process ends with _Exit
}
