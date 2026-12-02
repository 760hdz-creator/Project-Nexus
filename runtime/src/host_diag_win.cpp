// Windows host diagnostics: crash handler (VEH + dbghelp), PM_WATCHDOG host stack sampling, PM_WATCH_ADDR data
// breakpoint, abort/invalid-parameter stacks. POSIX twin: host_diag_posix.cpp.
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <utility>
#include "ppc_recomp_shared.h"
#include "memory.h"
#include "guest_call.h"
#include "scheduler.h"
#include "host_diag.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#pragma comment(lib, "dbghelp.lib")

// PM_WATCH_ADDR=<guest hex>[@<retrace>]: x64 data breakpoint (DR0, 4-byte write) on one guest word;
// every write prints the new value and the host (= recompiled guest) call chain, then continues.
// Fibers share the main host thread, so one thread's debug registers cover every guest thread.
static uint32_t g_watchAddr = 0, g_watchHits = 0;
static constexpr DWORD kArmWatchAddr = 0xE0504D01;
static void PrintHostLocation(uintptr_t rip);

static LONG WatchAddrHit(EXCEPTION_POINTERS* ep)
{
    CONTEXT* c = ep->ContextRecord;
    if (ep->ExceptionRecord->ExceptionCode == kArmWatchAddr)
    {
        c->ContextFlags |= CONTEXT_DEBUG_REGISTERS;
        c->Dr0 = uintptr_t(mem::Host(g_watchAddr));
        c->Dr7 = (c->Dr7 & ~0xF0003ull) | 1 | (1ull << 16) | (3ull << 18); // L0, RW0 = write, LEN0 = 4
        std::printf("watching guest word %08X\n", g_watchAddr);
        std::fflush(stdout);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!(c->Dr6 & 1))
        return EXCEPTION_CONTINUE_SEARCH;
    c->Dr6 = 0;
    c->ContextFlags |= CONTEXT_DEBUG_REGISTERS;
    // Only changes (a Gecko code may rewrite the same word every frame).
    static uint32_t last = 0xFFFFFFFF;
    const uint32_t now = mem::Read32(g_watchAddr);
    if (now == last)
        return EXCEPTION_CONTINUE_EXECUTION;
    last = now;
    if (g_watchHits++ < 200)
    {
        std::fprintf(stderr, "[watch] %08X = %08X (guest lr %08llX r3 %08X r4 %08X r5 %08X)\n", g_watchAddr, mem::Read32(g_watchAddr),
            (unsigned long long)g_mainCtx.lr, g_mainCtx.r3.u32, g_mainCtx.r4.u32, g_mainCtx.r5.u32);
        CONTEXT w = *c;
        STACKFRAME64 f{};
        f.AddrPC.Offset = w.Rip; f.AddrPC.Mode = AddrModeFlat;
        f.AddrFrame.Offset = w.Rbp; f.AddrFrame.Mode = AddrModeFlat;
        f.AddrStack.Offset = w.Rsp; f.AddrStack.Mode = AddrModeFlat;
        for (int depth = 0; depth < 8 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &f, &w,
            nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr); depth++)
            PrintHostLocation(uintptr_t(f.AddrPC.Offset));
        std::fflush(stderr);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Host fault -> recompiled function + generated source line (its comment is the PPC instruction).
static LONG CALLBACK CrashHandler(EXCEPTION_POINTERS* ep)
{
    auto code = ep->ExceptionRecord->ExceptionCode;
    if (code == kArmWatchAddr || code == EXCEPTION_SINGLE_STEP)
        return WatchAddrHit(ep);
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_BREAKPOINT && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_INT_OVERFLOW && code != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;
    // Read of guest 0x00000000-0x017FFFFF: zero page from now on (memory.h LowZeroRead), log the first ones.
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->ExceptionInformation[0] == 0 &&
        mem::LowZeroRead(uintptr_t(ep->ExceptionRecord->ExceptionInformation[1])))
    {
        static int logged = 0;
        if (logged++ < 32)
        {
            const uintptr_t a = uintptr_t(ep->ExceptionRecord->ExceptionInformation[1]);
            std::fprintf(stderr, "[mem] read of unmapped guest %08llX (guest lr %08llX): zero page, as Dolphin reads 0 (real Wii: crash)\n",
                (unsigned long long)(a - uintptr_t(mem::base)), (unsigned long long)g_mainCtx.lr);
            PrintHostLocation(uintptr_t(ep->ContextRecord->Rip));
            std::fflush(stderr);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    uintptr_t rip = ep->ContextRecord->Rip;
    std::fprintf(stderr, "\n*** host exception %08lX at %p\n", code, (void*)rip);
    if (code == EXCEPTION_ACCESS_VIOLATION)
    {
        uintptr_t a = ep->ExceptionRecord->ExceptionInformation[1];
        if (a >= uintptr_t(mem::base) && a < uintptr_t(mem::base) + 0x100000000ull)
            std::fprintf(stderr, "    %s guest address %08llX\n", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read", (unsigned long long)(a - uintptr_t(mem::base)));
        else
            std::fprintf(stderr, "    %s host address %p\n", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read", (void*)a);
    }

    HANDLE proc = GetCurrentProcess();
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = (SYMBOL_INFO*)buf;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (SymFromAddr(proc, rip, &disp, sym))
        std::fprintf(stderr, "    in %s+0x%llX\n", sym->Name, (unsigned long long)disp);
    IMAGEHLP_LINE64 line{ sizeof(line) };
    DWORD ldisp = 0;
    if (SymGetLineFromAddr64(proc, rip, &ldisp, &line))
        std::fprintf(stderr, "    %s:%lu\n", line.FileName, line.LineNumber);
    std::fprintf(stderr, "    guest lr=%08llX r1=%08X r3=%08X r4=%08X ctr=%08X r12=%08X\n", (unsigned long long)g_mainCtx.lr, g_mainCtx.r1.u32, g_mainCtx.r3.u32, g_mainCtx.r4.u32, g_mainCtx.ctr.u32, g_mainCtx.r12.u32);
    std::fprintf(stderr, "    r5-r31:");
    const PPCContext& m = g_mainCtx;
    int n = 0;
    for (const PPCRegister* r : { &m.r5, &m.r6, &m.r7, &m.r8, &m.r9, &m.r10, &m.r11, &m.r13, &m.r14, &m.r15, &m.r16, &m.r17,
             &m.r18, &m.r19, &m.r20, &m.r21, &m.r22, &m.r23, &m.r24, &m.r25, &m.r26, &m.r27, &m.r28, &m.r29, &m.r30, &m.r31 })
        std::fprintf(stderr, "%s %08X", n++ % 9 ? "" : "\n     ", r->u32);
    std::fprintf(stderr, "\n");
    if (g_currentCtx && g_currentCtx != &g_mainCtx)
    {
        const PPCContext& t = *g_currentCtx;
        std::fprintf(stderr, "    running thread %08X: lr=%08llX r1=%08X r3=%08X r4=%08X r5=%08X r28-r31: %08X %08X %08X %08X\n",
            mem::Read32(0x800000E4u), (unsigned long long)t.lr, t.r1.u32, t.r3.u32, t.r4.u32, t.r5.u32, t.r28.u32, t.r29.u32, t.r30.u32, t.r31.u32);
    }
    // host call chain = recompiled guest call chain
    CONTEXT c = *ep->ContextRecord;
    STACKFRAME64 f{};
    f.AddrPC.Offset = c.Rip; f.AddrPC.Mode = AddrModeFlat;
    f.AddrFrame.Offset = c.Rbp; f.AddrFrame.Mode = AddrModeFlat;
    f.AddrStack.Offset = c.Rsp; f.AddrStack.Mode = AddrModeFlat;
    for (int depth = 0; depth < 16 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, GetCurrentThread(), &f, &c,
        nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr); depth++)
        if (SymFromAddr(proc, f.AddrPC.Offset, &disp, sym))
            std::fprintf(stderr, "      %s\n", sym->Name);
    std::fflush(stderr);
    PmDumpRam();
    std::fflush(stdout); TerminateProcess(proc, 3);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void PrintHostLocation(uintptr_t rip)
{
    HANDLE proc = GetCurrentProcess();
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = (SYMBOL_INFO*)buf;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    IMAGEHLP_LINE64 line{ sizeof(line) };
    DWORD ldisp = 0;
    const char* name = SymFromAddr(proc, rip, &disp, sym) ? sym->Name : "?"; // before reading disp
    std::fprintf(stderr, "    %s+0x%llX", name, (unsigned long long)disp);
    if (SymGetLineFromAddr64(proc, rip, &ldisp, &line))
        std::fprintf(stderr, "  %s:%lu", line.FileName, line.LineNumber);
    std::fprintf(stderr, "\n");
}

// Host stack of a suspended thread: unwind only (no heap while it may hold the heap lock).
static int UnwindThread(HANDLE t, uintptr_t* pcs, int max)
{
    int n = 0;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_FULL;
    if (!GetThreadContext(t, &c))
        return 0;
    while (n < max && c.Rip)
    {
        pcs[n++] = uintptr_t(c.Rip);
        DWORD64 imageBase;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
        if (!fn)
        {
            c.Rip = *(DWORD64*)c.Rsp; // leaf function
            c.Rsp += 8;
            continue;
        }
        void* handlerData;
        DWORD64 establisher;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, fn, &c, &handlerData, &establisher, nullptr);
    }
    return n;
}

// Every other host thread's stack (render worker, pipeline compiler, audio...): hangs that are not
// on the guest thread (e.g. Aurora waiting on its render worker) show where each thread sits.
static void DumpOtherThreads(DWORD mainId)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 te{ sizeof(te) };
    const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self || te.th32ThreadID == mainId)
            continue;
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!t)
            continue;
        uintptr_t pcs[16];
        SuspendThread(t);
        const int n = UnwindThread(t, pcs, 16);
        ResumeThread(t);
        CloseHandle(t);
        std::fprintf(stderr, "host thread %lu:\n", te.th32ThreadID);
        for (int i = 0; i < n; i++)
            PrintHostLocation(pcs[i]);
    }
    CloseHandle(snap);
}

// PM_WATCHDOG=<seconds> (default 15): sample the main thread's host stack a few times, then exit.
static void StartWatchdogThread(HANDLE mainThread)
{
    const char* env = std::getenv("PM_WATCHDOG");
    int seconds = env ? std::atoi(env) : 15;
    if (seconds <= 0)
        return;
    CreateThread(nullptr, 0, [](void* p) -> DWORD {
        auto* args = (std::pair<HANDLE, int>*)p;
        Sleep(DWORD(args->second) * 1000);
        // Backstop: if a dump below deadlocks (the main thread can be suspended holding a lock it
        // needs), still exit with the watchdog code.
        CreateThread(nullptr, 0, [](void*) -> DWORD { Sleep(10000); TerminateProcess(GetCurrentProcess(), 4); return 0; }, nullptr, 0, nullptr);
        bool sameStack = true;
        uintptr_t firstTop = 0;
        for (int sample = 0; sample < 3; sample++)
        {
            // While suspended only unwind (no heap: the main thread may hold the heap lock, and
            // dbghelp/printf allocate); symbolize after resuming.
            uintptr_t pcs[12];
            SuspendThread(args->first);
            const int n = UnwindThread(args->first, pcs, 12);
            ResumeThread(args->first);
            const uintptr_t top = n > 4 ? pcs[4] : 0; // below sleep/wait frames
            if (sample == 0)
                firstTop = top;
            sameStack &= top == firstTop;
            std::fprintf(stderr, "watchdog sample %d: guest lr=%08llX r1=%08X r3=%08X\n", sample, (unsigned long long)g_mainCtx.lr, g_mainCtx.r1.u32, g_mainCtx.r3.u32);
            for (int i = 0; i < n; i++)
                PrintHostLocation(pcs[i]);
            Sleep(500);
        }
        // Other host threads only when the guest looks stuck (main stack top identical in all samples;
        // PM_WATCHDOG_ALL=1 always).
        if (std::getenv("PM_WATCHDOG_ALL") || sameStack)
            DumpOtherThreads(GetThreadId(args->first));
        sched::DumpThreads();
        PmDumpRam();
        PmDumpWords();
        std::fflush(stderr);
        std::fflush(stdout); TerminateProcess(GetCurrentProcess(), 4);
        return 0;
    }, new std::pair<HANDLE, int>(mainThread, seconds), 0, nullptr);
}


// abort() / invalid CRT parameter (fail-fast, invisible to the VEH): print the host stack first.
static void PrintCurrentStack(const char* why)
{
    std::fprintf(stderr, "\n*** %s\n", why);
    void* frames[32];
    USHORT n = CaptureStackBackTrace(1, 32, frames, nullptr);
    for (USHORT i = 0; i < n; i++)
        PrintHostLocation(uintptr_t(frames[i]));
    std::fprintf(stderr, "    guest lr=%08llX\n", (unsigned long long)g_mainCtx.lr);
    std::fflush(stderr);
}


namespace host
{
    void SymbolsChanged()
    {
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n && n < MAX_PATH)
        {
            *wcsrchr(exe, L'\\') = 0; // game.pdb lies next to us (the install may have moved since it was linked)
            SymSetSearchPathW(GetCurrentProcess(), exe);
        }
        SymRefreshModuleList(GetCurrentProcess());
    }

    void InstallCrashHandlers()
    {
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        AddVectoredExceptionHandler(1, CrashHandler);
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        signal(SIGABRT, [](int) { PrintCurrentStack("abort()"); std::fflush(stdout); TerminateProcess(GetCurrentProcess(), 5); });
        _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
            PrintCurrentStack("invalid CRT parameter"); std::fflush(stdout); TerminateProcess(GetCurrentProcess(), 6); });
    }

    void StartWatchdog()
    {
        HANDLE mainThread = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &mainThread, 0, FALSE, DUPLICATE_SAME_ACCESS);
        StartWatchdogThread(mainThread);
    }

    void ArmWatchAddr(uint32_t guest)
    {
        g_watchAddr = guest;
        RaiseException(kArmWatchAddr, 0, 0, nullptr);
    }
}
