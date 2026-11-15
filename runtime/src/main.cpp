// Project M runtime entry: map guest memory, load the pre-linked Brawl image, fill the
// function table, then run the game's own __start (_xstart) on the main guest thread.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <filesystem>
#include "ppc_recomp_shared.h"
#include "memory.h"
#include "hle/gecko.h"
#include "loader.h"
#include "guest_call.h"
#include "scheduler.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#pragma comment(lib, "dbghelp.lib")

static PPCContext g_mainCtx;
std::filesystem::path g_root;

// PM_RAMDUMP=<path>: MEM1 (+ <path>.mem2, <path>.home = module homes) at exit or crash (tools/syringe_rec.py diffs it against the image)
static void DumpRam()
{
    if (const char* rd = std::getenv("PM_RAMDUMP"))
        if (FILE* f = std::fopen(rd, "wb"))
        {
            std::fwrite(mem::Host(mem::MEM1_BASE), 1, mem::MEM1_SIZE, f);
            std::fclose(f);
            if (FILE* f2 = std::fopen((std::string(rd) + ".mem2").c_str(), "wb"))
            {
                std::fwrite(mem::Host(mem::MEM2_BASE), 1, mem::MEM2_SIZE, f2);
                std::fclose(f2);
            }
            // Module homes (REX BrawlEx patches home-resident code and fills tables in its own data).
            if (FILE* f3 = std::fopen((std::string(rd) + ".home").c_str(), "wb"))
            {
                std::fwrite(mem::Host(mem::HOMES_BASE), 1, mem::HOMES_SIZE, f3);
                std::fclose(f3);
            }
        }
}

// Script token DUMP (hle/pad.cpp): MEM1 to <PM_RAMDUMP>.<n>.
void PmDumpMem1()
{
    static int n = 0;
    const char* rd = std::getenv("PM_RAMDUMP");
    if (!rd)
        return;
    const std::string path = std::string(rd) + "." + std::to_string(++n);
    if (FILE* f = std::fopen(path.c_str(), "wb"))
    {
        std::fwrite(mem::Host(mem::MEM1_BASE), 1, mem::MEM1_SIZE, f);
        std::fclose(f);
        std::printf("[dump] %s\n", path.c_str());
    }
}

static uint32_t g_watchPage = 0, g_watchAt = 0;
static void PmArmWatchAddr(uint32_t retrace);
// Called each VI retrace (scheduler) and at boot: arms PM_WATCH_PAGE.
void PmArmWatchPage(uint32_t retrace)
{
    PmArmWatchAddr(retrace);
    if (!g_watchPage || retrace != g_watchAt)
        return;
    DWORD old;
    VirtualProtect(mem::Host(g_watchPage), 0x1000, PAGE_READONLY, &old);
    std::printf("watching guest page %08X\n", g_watchPage);
}

// PM_WATCH_ADDR=<guest hex>[@<retrace>]: x64 data breakpoint (DR0, 4-byte write) on one guest word;
// every write prints the new value and the host (= recompiled guest) call chain, then continues.
// Fibers share the main host thread, so one thread's debug registers cover every guest thread.
static uint32_t g_watchAddr = 0, g_watchAddrAt = 0, g_watchHits = 0;
static constexpr DWORD kArmWatchAddr = 0xE0504D01;
static void PrintHostLocation(uintptr_t rip);

static void PmArmWatchAddr(uint32_t retrace)
{
    if (g_watchAddr && retrace == g_watchAddrAt)
        RaiseException(kArmWatchAddr, 0, 0, nullptr);
}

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
    DumpRam();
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
static void StartWatchdog(HANDLE mainThread)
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
        DumpRam();
        // PM_DUMP=<hex addr>:<words>,... prints guest words at exit (e.g. runtime code patches)
        if (const char* d = std::getenv("PM_DUMP"))
            for (const char* p = d; *p;)
            {
                char* end;
                uint32_t a = uint32_t(std::strtoul(p, &end, 16)), n = *end == ':' ? uint32_t(std::strtoul(end + 1, &end, 10)) : 8;
                for (uint32_t i = 0; i < n; i++)
                    std::fprintf(stderr, "%s%08X", i % 8 ? " " : i ? "\n  " : "dump ", mem::Read32(a + i * 4));
                std::fprintf(stderr, "  (from %08X)\n", a);
                p = *end == ',' ? end + 1 : end;
                if (end == p && *p) break;
            }
        std::fflush(stderr);
        std::fflush(stdout); TerminateProcess(GetCurrentProcess(), 4);
        return 0;
    }, new std::pair<HANDLE, int>(mainThread, seconds), 0, nullptr);
}

static std::filesystem::path FindRoot(const char* argv0)
{
    // Dev layout: runtime/build/projectm.exe -> repo root two levels up; else current directory.
    auto exeDir = std::filesystem::absolute(argv0).parent_path();
    for (auto p = exeDir; !p.empty() && p != p.parent_path(); p = p.parent_path())
    {
        if (std::filesystem::exists(p / "assets" / PM_IMAGE ".elf"))
            return p;
    }
    return std::filesystem::current_path();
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

namespace session { void PreBoot(const std::filesystem::path& root); }
int main(int argc, char** argv)
{
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    AddVectoredExceptionHandler(1, CrashHandler);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, [](int) { PrintCurrentStack("abort()"); std::fflush(stdout); TerminateProcess(GetCurrentProcess(), 5); });
    _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
        PrintCurrentStack("invalid CRT parameter"); std::fflush(stdout); TerminateProcess(GetCurrentProcess(), 6); });

    auto root = argc > 1 ? std::filesystem::path(argv[1]) : FindRoot(argv[0]);
    g_root = root;
    std::printf("Project Nexus runtime, root %s\n", root.string().c_str());

    const uint32_t tableSize = uint32_t(PPC_CODE_SIZE * 2);
    if (!mem::Init(tableSize))
    {
        std::fprintf(stderr, "memory map failed\n");
        return 1;
    }

    uint32_t entry = 0;
    if (!LoadGameImage(root, entry) || !SetupLowMemory(root))
        return 1;

    size_t mapped = 0;
    for (size_t i = 0; PPCFuncMappings[i].host != nullptr; i++, mapped++)
        PPC_LOOKUP_FUNC(mem::base, PPCFuncMappings[i].guest) = PPCFuncMappings[i].host;
    gecko::Install();
    std::printf("function table: %zu entries\n", mapped);
    // PM_MISSING_FUNC=1: empty function-table slots report the call (ctr, lr) instead of jumping to 0.
    if (std::getenv("PM_MISSING_FUNC"))
    {
        for (uint64_t a = PPC_CODE_BASE; a < PPC_CODE_BASE + PPC_CODE_SIZE; a += 4)
        {
            auto& slot = PPC_LOOKUP_FUNC(mem::base, uint32_t(a));
            if (!slot)
                slot = [](PPCContext& ctx, uint8_t*) {
                    std::fprintf(stderr, "*** call to a guest address with no function: ctr=%08X lr=%08llX r12=%08X\n",
                        ctx.ctr.u32, (unsigned long long)ctx.lr, ctx.r12.u32);
                    std::abort();
                };
        }
    }

    HANDLE mainThread = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &mainThread, 0, FALSE, DUPLICATE_SAME_ACCESS);
    StartWatchdog(mainThread);

    // PM_WATCH_PAGE=<guest hex>[@<retrace>]: make that 4 KB page read-only (from VI retrace n);
    // the first guest write crashes with its location.
    if (const char* w = std::getenv("PM_WATCH_PAGE"))
    {
        g_watchPage = uint32_t(std::strtoul(w, nullptr, 16)) & ~0xFFFu;
        const char* at = std::strchr(w, '@');
        g_watchAt = at ? uint32_t(std::strtoul(at + 1, nullptr, 10)) : 0;
        if (!g_watchAt)
            PmArmWatchPage(0);
    }

    if (const char* w = std::getenv("PM_WATCH_ADDR"))
    {
        g_watchAddr = uint32_t(std::strtoul(w, nullptr, 16)) & ~3u;
        const char* at = std::strchr(w, '@');
        g_watchAddrAt = at ? uint32_t(std::strtoul(at + 1, nullptr, 10)) : 0;
        if (!g_watchAddrAt)
            PmArmWatchAddr(0);
    }

    g_mainCtx = {};
    g_mainCtx.fpscr.csr = g_mainCtx.fpscr.getcsr(); // keep host FP exceptions masked (zero csr unmasks all)
    g_currentCtx = &g_mainCtx;
    session::PreBoot(root); // room players: meet the other game and take the host's save before frame 0
    sched::InitMainThread();
    std::printf("jumping to __start %08X\n", entry);
    std::fflush(stdout);
    _xstart(g_mainCtx, mem::base);
    std::printf("__start returned\n");
    return 0;
}
