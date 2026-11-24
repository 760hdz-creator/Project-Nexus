#pragma once
// Host diagnostics, one backend per OS (host_diag_win.cpp, host_diag_posix.cpp). Exit codes: 3 = host crash
// (guest address + recompiled function printed), 4 = PM_WATCHDOG timer, 5 = abort(), 6 = invalid CRT parameter.
#include <cstdint>

struct PPCContext;
extern PPCContext g_mainCtx; // main.cpp: main guest thread context (registers shown in crash reports)

void PmDumpRam();   // main.cpp: PM_RAMDUMP files
void PmDumpWords(); // main.cpp: PM_DUMP words to stderr

namespace host
{
    void InstallCrashHandlers();
    void SymbolsChanged();            // the game library was loaded: crash reports can name its functions
    void StartWatchdog();             // PM_WATCHDOG=<seconds> (default 15, 0 = off), from the main thread
    void ArmWatchAddr(uint32_t guest); // write watch on one guest word (PM_WATCH_ADDR)
}
