// Project M runtime entry: map guest memory, load the pre-linked Brawl image, fill the
// function table, then run the game's own __start (_xstart) on the main guest thread.
#include <cstdio>
#include <cstdlib>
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
#pragma comment(lib, "dbghelp.lib")

static PPCContext g_mainCtx;
std::filesystem::path g_root;

// Host fault -> recompiled function + generated source line (its comment is the PPC instruction).
static LONG CALLBACK CrashHandler(EXCEPTION_POINTERS* ep)
{
    auto code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_BREAKPOINT && code != EXCEPTION_ILLEGAL_INSTRUCTION)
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
    std::fprintf(stderr, "    guest lr=%08llX r1=%08X r3=%08X r4=%08X\n", (unsigned long long)g_mainCtx.lr, g_mainCtx.r1.u32, g_mainCtx.r3.u32, g_mainCtx.r4.u32);
    std::fflush(stderr);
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
    std::fprintf(stderr, "    %s+0x%llX", SymFromAddr(proc, rip, &disp, sym) ? sym->Name : "?", (unsigned long long)disp);
    if (SymGetLineFromAddr64(proc, rip, &ldisp, &line))
        std::fprintf(stderr, "  %s:%lu", line.FileName, line.LineNumber);
    std::fprintf(stderr, "\n");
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
        for (int sample = 0; sample < 3; sample++)
        {
            SuspendThread(args->first);
            CONTEXT c{};
            c.ContextFlags = CONTEXT_FULL;
            GetThreadContext(args->first, &c);
            std::fprintf(stderr, "watchdog sample %d: guest lr=%08llX r1=%08X r3=%08X\n", sample, (unsigned long long)g_mainCtx.lr, g_mainCtx.r1.u32, g_mainCtx.r3.u32);
            STACKFRAME64 f{};
            f.AddrPC.Offset = c.Rip; f.AddrPC.Mode = AddrModeFlat;
            f.AddrFrame.Offset = c.Rbp; f.AddrFrame.Mode = AddrModeFlat;
            f.AddrStack.Offset = c.Rsp; f.AddrStack.Mode = AddrModeFlat;
            for (int depth = 0; depth < 12 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), args->first, &f, &c,
                nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr); depth++)
                PrintHostLocation(uintptr_t(f.AddrPC.Offset));
            ResumeThread(args->first);
            Sleep(500);
        }
        sched::DumpThreads();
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
    std::printf("Project M runtime, root %s\n", root.string().c_str());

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

    // PM_WATCH_PAGE=<guest hex>: make that 4 KB page read-only; the first guest write crashes with its location.
    if (const char* w = std::getenv("PM_WATCH_PAGE"))
    {
        DWORD old;
        uint32_t page = uint32_t(std::strtoul(w, nullptr, 16)) & ~0xFFFu;
        VirtualProtect(mem::Host(page), 0x1000, PAGE_READONLY, &old);
        std::printf("watching guest page %08X\n", page);
    }

    g_mainCtx = {};
    g_mainCtx.fpscr.csr = g_mainCtx.fpscr.getcsr(); // keep host FP exceptions masked (zero csr unmasks all)
    g_currentCtx = &g_mainCtx;
    sched::InitMainThread();
    std::printf("jumping to __start %08X\n", entry);
    std::fflush(stdout);
    _xstart(g_mainCtx, mem::base);
    std::printf("__start returned\n");
    return 0;
}
