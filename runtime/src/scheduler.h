#pragma once
#include <cstdint>
#include <functional>

// Guest threads as host fibers on one host thread (docs/design_runtime.md).
namespace sched
{
    void InitMainThread();                    // call once on the host main thread before __start
    void Pump(bool block);                     // run due interrupt sources (VI retrace, alarms, deferred callbacks)
    void PollStarved();                        // frame end (GXCopyDisp): run overdue interrupts when frames never idle
    void Defer(std::function<void()> fn);
    void DeferIo(std::function<void()> fn);    // Defer for an IOS/DVD reply (counted: rollback never rewinds across I/O)
    uint64_t IoCount();                        // async I/O replies queued so far (rollback windows)
    bool IoPending();      // run at the next interrupt point (IOS/DVD async replies)
    void SetDecrementer(uint32_t ticks);       // PPCMtdec: fire the decrementer exception after `ticks` timebase ticks
    uint32_t RetraceQueue();                   // guest OSThreadQueue woken on every VI retrace
    void DumpThreads();                        // watchdog diagnostics
    bool RunDeferred();                        // run queued deferred replies now (as interrupts); false if none
    void RunInterrupt(const std::function<void()>& fn); // interrupt work from a running thread: scheduler locked, no switch inside
}
