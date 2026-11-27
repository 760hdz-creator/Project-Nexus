// POSIX host diagnostics (Linux; Android later): crash signals -> guest address + host call chain, PM_WATCHDOG
// host stack sampling (SIGUSR2 to the main thread), abort() stack. Windows twin: host_diag_win.cpp.
// Symbol names come from dladdr/backtrace_symbols (link with -rdynamic); file:line via addr2line on the printed
// offsets. PM_WATCH_ADDR (x86 debug registers) is Windows-only for now.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>
#include <thread>
#include <chrono>
#include <dlfcn.h>
#include <pthread.h>
#include <ucontext.h>
#include <unistd.h>
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#define PM_HAVE_BACKTRACE 1
#endif
#if __has_include(<cxxabi.h>)
#include <cxxabi.h>
#endif
#include "ppc_recomp_shared.h"
#include "memory.h"
#include "guest_call.h"
#include "scheduler.h"
#include "host_diag.h"

namespace
{
    void PrintHostLocation(void* pc)
    {
        Dl_info info{};
        if (dladdr(pc, &info) && info.dli_sname)
        {
            const char* name = info.dli_sname;
            char* demangled = nullptr;
#if __has_include(<cxxabi.h>)
            int status = 0;
            demangled = abi::__cxa_demangle(name, nullptr, nullptr, &status);
            if (demangled)
                name = demangled;
#endif
            std::fprintf(stderr, "    %s+0x%lX\n", name, (unsigned long)((char*)pc - (char*)info.dli_saddr));
            std::free(demangled);
        }
        else if (info.dli_fname)
            std::fprintf(stderr, "    %s+0x%lX\n", info.dli_fname, (unsigned long)((char*)pc - (char*)info.dli_fbase));
        else
            std::fprintf(stderr, "    %p\n", pc);
    }

    int Backtrace(void** pcs, int max)
    {
#ifdef PM_HAVE_BACKTRACE
        return backtrace(pcs, max);
#else
        (void)pcs, (void)max;
        return 0;
#endif
    }

    void PrintGuestRegs()
    {
        std::fprintf(stderr, "    guest lr=%08llX r1=%08X r3=%08X r4=%08X ctr=%08X r12=%08X\n", (unsigned long long)g_mainCtx.lr,
            g_mainCtx.r1.u32, g_mainCtx.r3.u32, g_mainCtx.r4.u32, g_mainCtx.ctr.u32, g_mainCtx.r12.u32);
        std::fprintf(stderr, "    r24-r31:");
        for (const PPCRegister* r : { &g_mainCtx.r24, &g_mainCtx.r25, &g_mainCtx.r26, &g_mainCtx.r27, &g_mainCtx.r28, &g_mainCtx.r29, &g_mainCtx.r30, &g_mainCtx.r31 })
            std::fprintf(stderr, " %08X", r->u32);
        std::fprintf(stderr, "\n");
        if (g_currentCtx && g_currentCtx != &g_mainCtx)
        {
            const PPCContext& t = *g_currentCtx;
            std::fprintf(stderr, "    running thread %08X: lr=%08llX r1=%08X r3=%08X r4=%08X r5=%08X r28-r31: %08X %08X %08X %08X\n",
                mem::Read32(0x800000E4u), (unsigned long long)t.lr, t.r1.u32, t.r3.u32, t.r4.u32, t.r5.u32, t.r28.u32, t.r29.u32, t.r30.u32, t.r31.u32);
        }
    }

    void* FaultPc(void* uc)
    {
        auto* u = (ucontext_t*)uc;
#if defined(__x86_64__)
        return (void*)u->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
        return (void*)u->uc_mcontext.pc;
#else
        (void)u;
        return nullptr;
#endif
    }

    // Host fault -> guest address (when inside the 4 GB guest window) + recompiled call chain.
    void CrashSignal(int sig, siginfo_t* si, void* uc)
    {
#if defined(__x86_64__)
        // Read of guest 0x00000000-0x017FFFFF: zero page from now on (memory.h LowZeroRead). Page-fault error code bit 1 = write.
        if (sig == SIGSEGV && !(((ucontext_t*)uc)->uc_mcontext.gregs[REG_ERR] & 2) && mem::LowZeroRead(uintptr_t(si->si_addr)))
        {
            static int logged = 0;
            if (logged++ < 32)
            {
                std::fprintf(stderr, "[mem] read of unmapped guest %08llX (guest lr %08llX): zero page, as Dolphin reads 0 (real Wii: crash)\n",
                    (unsigned long long)(uintptr_t(si->si_addr) - uintptr_t(mem::base)), (unsigned long long)g_mainCtx.lr);
                std::fflush(stderr);
            }
            return;
        }
#endif
        void* pc = FaultPc(uc);
        std::fprintf(stderr, "\n*** host signal %d (%s) at %p\n", sig, strsignal(sig), pc);
        if (sig == SIGSEGV || sig == SIGBUS)
        {
            const uintptr_t a = uintptr_t(si->si_addr);
            if (a >= uintptr_t(mem::base) && a < uintptr_t(mem::base) + 0x100000000ull)
                std::fprintf(stderr, "    guest address %08llX\n", (unsigned long long)(a - uintptr_t(mem::base)));
            else
                std::fprintf(stderr, "    host address %p\n", (void*)a);
        }
        if (pc)
            PrintHostLocation(pc);
        PrintGuestRegs();
        void* pcs[24];
        const int n = Backtrace(pcs, 24);
        for (int i = 0; i < n; i++)
            PrintHostLocation(pcs[i]);
        std::fflush(stderr);
        PmDumpRam();
        std::fflush(stdout);
        _exit(3);
    }

    // Watchdog sampling: the main thread records its own stack on SIGUSR2.
    std::atomic<int> g_sampleCount{ -1 };
    void* g_samplePcs[16];
    void SampleSignal(int)
    {
        g_sampleCount.store(Backtrace(g_samplePcs, 16), std::memory_order_release);
    }

    pthread_t g_mainThread;
    int g_watchdogSeconds = 0;

    void WatchdogThread()
    {
        std::this_thread::sleep_for(std::chrono::seconds(g_watchdogSeconds));
        // Backstop: a dump below can deadlock (main thread interrupted holding a lock); still exit with code 4.
        std::thread([] { std::this_thread::sleep_for(std::chrono::seconds(10)); _exit(4); }).detach();
        for (int sample = 0; sample < 3; sample++)
        {
            g_sampleCount.store(-1);
            pthread_kill(g_mainThread, SIGUSR2);
            for (int i = 0; i < 200 && g_sampleCount.load(std::memory_order_acquire) < 0; i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::fprintf(stderr, "watchdog sample %d: guest lr=%08llX r1=%08X r3=%08X\n", sample, (unsigned long long)g_mainCtx.lr, g_mainCtx.r1.u32, g_mainCtx.r3.u32);
            for (int i = 0, n = g_sampleCount.load(); i < n; i++)
                PrintHostLocation(g_samplePcs[i]);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        sched::DumpThreads();
        PmDumpRam();
        PmDumpWords();
        std::fflush(stderr);
        std::fflush(stdout);
        _exit(4);
    }
}

namespace host
{
    void SymbolsChanged() {} // backtrace_symbols reads the loaded libraries when it prints

    void InstallCrashHandlers()
    {
        // Alternate signal stack: a guest-thread fiber that overflows its stack still gets a report.
        static char altStack[256 * 1024];
        stack_t ss{};
        ss.ss_sp = altStack;
        ss.ss_size = sizeof(altStack);
        sigaltstack(&ss, nullptr);

        struct sigaction sa{};
        sa.sa_sigaction = CrashSignal;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        for (int sig : { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP })
            sigaction(sig, &sa, nullptr);

        signal(SIGABRT, [](int) {
            std::fprintf(stderr, "\n*** abort()\n");
            void* pcs[32];
            const int n = Backtrace(pcs, 32);
            for (int i = 1; i < n; i++)
                PrintHostLocation(pcs[i]);
            std::fprintf(stderr, "    guest lr=%08llX\n", (unsigned long long)g_mainCtx.lr);
            std::fflush(stderr);
            std::fflush(stdout);
            _exit(5);
        });

        struct sigaction su{};
        su.sa_handler = SampleSignal;
        su.sa_flags = SA_RESTART | SA_ONSTACK;
        sigemptyset(&su.sa_mask);
        sigaction(SIGUSR2, &su, nullptr);
    }

    void StartWatchdog()
    {
        const char* env = std::getenv("PM_WATCHDOG");
        g_watchdogSeconds = env ? std::atoi(env) : 15;
        if (g_watchdogSeconds <= 0)
            return;
        g_mainThread = pthread_self();
        std::thread(WatchdogThread).detach();
    }

    void ArmWatchAddr(uint32_t guest)
    {
        std::fprintf(stderr, "PM_WATCH_ADDR %08X: not supported on this OS (use PM_WATCH_PAGE)\n", guest);
    }
}
