// Uniprocessor guest scheduler. The guest's own OSThread structures and run queue (decomp
// OSThread.c) stay authoritative; SelectThread is ported here and its context switch becomes a
// fiber switch. Interrupt sources are polled from the idle loop with Reschedule raised, exactly
// where the real OS would take them (interrupt handlers never switch threads directly).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <thread>
#include <unordered_map>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "scheduler.h"
#include "guest_call.h"
extern "C" uint64_t PpcGuestTimebase();
void PmArmWatchPage(uint32_t retrace); // main.cpp
#include "memory.h"
#include "audio/audio_out.h"

#include "fiber.h"

using mem::Read32;
using mem::Write32;

// Guest globals (decomp RSBE01_02 symbols.txt / OSHardware.h)
constexpr uint32_t OS_CURRENT_CONTEXT = 0x800000D4, OS_CURRENT_CONTEXT_PHYS = 0x800000C0, OS_CURRENT_THREAD = 0x800000E4;
constexpr uint32_t G_RUN_QUEUE = 0x804DD870, G_IDLE_CONTEXT = 0x804DD970;
constexpr uint32_t G_RESCHEDULE = 0x805A06F0, G_RUN_QUEUE_HINT = 0x805A06F4, G_RUN_QUEUE_BITS = 0x805A06F8;
// OSThread fields
constexpr uint32_t T_STATE = 0x2C8, T_PRIORITY = 0x2D0, T_QUEUE = 0x2DC, T_NEXT = 0x2E0, T_PREV = 0x2E4;
constexpr uint16_t STATE_READY = 1, STATE_RUNNING = 2;
// OSContext fields
constexpr uint32_t C_GPR = 0x0, C_LR = 0x84, C_SRR0 = 0x198, C_SRR1 = 0x19C, C_GQR = 0x1A4;
// Our own guest scratch area (mem::SCRATCH_BASE page, below the SD handles and the irq stack).
constexpr uint32_t G_RETRACE_QUEUE = 0x84000000, G_EXC_CONTEXT = 0x84000100;

namespace
{
    struct GuestThread
    {
        uint32_t thread = 0;
        void* fiber = nullptr;
        PPCContext* ctx = nullptr;
        uint32_t sleepCaller = 0; // lr at the last OSSleepThread (diagnostics)
    };

    std::unordered_map<uint32_t, GuestThread*> threads;
    GuestThread* running = nullptr;
    void* mainFiber = nullptr;

    std::deque<std::function<void()>> deferred;
    using clock = std::chrono::steady_clock;
    clock::time_point nextRetrace;
    bool decArmed = false;
    clock::time_point decDeadline;
    uint64_t decDeadlineTb = 0; // the same deadline in guest time (menu lockstep fires by it)
    constexpr auto RETRACE_PERIOD = std::chrono::nanoseconds(16683350); // 59.94 Hz
    constexpr auto AUDIO_PERIOD = std::chrono::microseconds(3000);      // one AX frame: 96 samples @ 32 kHz
    clock::time_point nextAudio;
    constexpr size_t AUDIO_LOW = audio_out::CUSHION_FRAMES; // 40 ms queued on the device: top up below this
    // PM_SCHED_LOG=1 logs from boot; PM_SCHED_LOG=<n> > 1 starts at VI retrace n.
    const long logSchedFrom = std::getenv("PM_SCHED_LOG") ? std::atol(std::getenv("PM_SCHED_LOG")) : -1;
    bool logSched = logSchedFrom == 1;

    uint16_t Read16(uint32_t a) { return mem::Read16(a); }
    void Write16(uint32_t a, uint16_t v) { mem::Write16(a, v); }

    void SetRun(uint32_t t)
    {
        int32_t prio = int32_t(Read32(t + T_PRIORITY));
        uint32_t queue = G_RUN_QUEUE + prio * 8;
        Write32(t + T_QUEUE, queue);
        uint32_t tail = Read32(queue + 4);
        if (tail == 0) Write32(queue, t);
        else Write32(tail + T_NEXT, t);
        Write32(t + T_PREV, tail);
        Write32(t + T_NEXT, 0);
        Write32(queue + 4, t);
        Write32(G_RUN_QUEUE_BITS, Read32(G_RUN_QUEUE_BITS) | (1u << (31 - prio)));
        Write32(G_RUN_QUEUE_HINT, 1);
    }

    void ThreadEntry(void* param);

    GuestThread* FiberFor(uint32_t t)
    {
        auto it = threads.find(t);
        if (it != threads.end())
            return it->second;
        auto* g = new GuestThread();
        g->thread = t;
        g->ctx = new PPCContext{};
        g->fiber = fiber::Create(256 * 1024, ThreadEntry, g);
        threads[t] = g;
        return g;
    }

    // First run of a guest thread: registers from the OSContext that OSCreateThread built.
    void ThreadEntry(void* param)
    {
        auto* g = (GuestThread*)param;
        PPCContext& c = *g->ctx;
        c = {};
        c.fpscr.csr = c.fpscr.getcsr();
        uint32_t t = g->thread;
        PPCRegister* gpr[32] = { &c.r0, &c.r1, &c.r2, &c.r3, &c.r4, &c.r5, &c.r6, &c.r7, &c.r8, &c.r9, &c.r10,
            &c.r11, &c.r12, &c.r13, &c.r14, &c.r15, &c.r16, &c.r17, &c.r18, &c.r19, &c.r20, &c.r21, &c.r22,
            &c.r23, &c.r24, &c.r25, &c.r26, &c.r27, &c.r28, &c.r29, &c.r30, &c.r31 };
        for (int i = 0; i < 32; i++)
            gpr[i]->u64 = Read32(t + C_GPR + i * 4);
        for (int i = 0; i < 8; i++)
            c.gqr[i] = Read32(t + C_GQR + i * 4);
        c.msr = Read32(t + C_SRR1);
        uint32_t entry = Read32(t + C_SRR0);
        uint32_t exitFn = Read32(t + C_LR);
        c.lr = exitFn;
        (PPC_LOOKUP_FUNC(mem::base, entry))(c, mem::base);
        if (exitFn)
            (PPC_LOOKUP_FUNC(mem::base, exitFn))(c, mem::base); // OSExitThread(result): never returns
        for (;;)
            fiber::Switch(mainFiber);
    }

    void SwitchTo(uint32_t t)
    {
        GuestThread* g = FiberFor(t);
        if (g == running)
            return;
        running = g;
        g_currentCtx = g->ctx;
        fiber::Switch(g->fiber);
        // Resumed: the host FP control word (rounding, flush-to-zero) is global, but each guest context caches
        // its own (fpscr.csr; recompiled code only rewrites the host's when its cache differs). Load ours, or
        // denormal flushing would depend on which thread ran last (rollback: reverb tails differed on replay).
        running->ctx->fpscr.setcsr(running->ctx->fpscr.csr);
    }

    void RunRetrace();
}

namespace audio { void RunFrame(); } // hle/audio.cpp
namespace rollback { bool Active(); }
namespace menulock { bool On(); }
namespace session { bool MenuLockstep(); } // a lockstep scene is running (frames advance guest time)
namespace session { void MenuWatch(uint64_t frameSerial); } // net/session.cpp: leaves a stalled lockstep scene
namespace timebase { uint64_t FrameSerial(); void EndFrameMode(); }
namespace timebase { extern bool g_inInterrupt; } // timebase.cpp

namespace sched
{
    uint32_t RetraceQueue() { return G_RETRACE_QUEUE; }

    // Guest thread list (OS active queue 0x800000DC, linked by nextActive 0x2FC) for the watchdog.
    void DumpThreads()
    {
        uint32_t cur = Read32(OS_CURRENT_THREAD);
        std::fprintf(stderr, "guest threads (current %08X, RunQueueBits %08X, Reschedule %d):\n", cur, Read32(G_RUN_QUEUE_BITS), int32_t(Read32(G_RESCHEDULE)));
        for (uint32_t t = Read32(0x800000DC), n = 0; t && n < 64; t = Read32(t + 0x2FC), n++)
        {
            auto it = threads.find(t);
            std::fprintf(stderr, "  %08X state=%u prio=%d suspend=%d queue=%08X entry=%08X lr=%08llX sleptFrom=%08X\n", t, Read16(t + T_STATE),
                int32_t(Read32(t + T_PRIORITY)), int32_t(Read32(t + 0x2CC)), Read32(t + T_QUEUE), Read32(t + C_SRR0),
                it != threads.end() && it->second->ctx ? (unsigned long long)it->second->ctx->lr : 0ull,
                it != threads.end() ? it->second->sleepCaller : 0u);
        }
        // OSAlarm queue (AlarmQueue .sbss 0x805A0678: head, tail; alarm: handler 0, tag 4, fire 8, prev 0x10, next 0x14, period 0x18)
        auto ms = [](clock::time_point t) { return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(t - clock::now()).count(); };
        std::fprintf(stderr, "alarms (dec armed %d in %lld ms, tb %llu):\n", decArmed, ms(decDeadline), (unsigned long long)PpcGuestTimebase());
        for (uint32_t a = Read32(0x805A0678), n = 0; a && n < 64; a = Read32(a + 0x14), n++)
            std::fprintf(stderr, "  %08X handler=%08X fire=%08X%08X period=%08X%08X\n", a, Read32(a), Read32(a + 8), Read32(a + 12), Read32(a + 0x18), Read32(a + 0x1C));
    }

    void InitMainThread()
    {
        mainFiber = fiber::FromThread();
        // The main guest thread (DefaultThread) is registered on the first SelectThread call.
        running = new GuestThread();
        running->fiber = mainFiber;
        running->ctx = g_currentCtx;
        Write32(G_RETRACE_QUEUE, 0);
        Write32(G_RETRACE_QUEUE + 4, 0);
        nextRetrace = clock::now() + RETRACE_PERIOD;
        nextAudio = clock::now() + AUDIO_PERIOD;
    }

    // Async I/O activity (every deferred IOS/DVD reply): rollback never rewinds across it.
    uint64_t ioCount = 0;
    int ioPending = 0;
    void Defer(std::function<void()> fn) { deferred.push_back(std::move(fn)); }
    void DeferIo(std::function<void()> fn)
    {
        ++ioCount;
        ++ioPending;
        deferred.push_back([fn = std::move(fn)] { --ioPending; fn(); });
    }
    uint64_t IoCount() { return ioCount; }
    bool IoPending() { return ioPending != 0; }

    void SetDecrementer(uint32_t ticks)
    {
        // Timebase 60.75 MHz; the decrementer counts at the same rate.
        decArmed = int32_t(ticks) >= 0;
        if (logSched) std::printf("[sched] mtdec %d\n", int32_t(ticks));
        decDeadline = clock::now() + std::chrono::nanoseconds(uint64_t(ticks) * 1000000000ull / 60750000ull);
        decDeadlineTb = PpcGuestTimebase() + ticks;
    }

    // Guest time as interrupt work sees it (frame mode: the current frame's time).
    uint64_t InterruptTime()
    {
        const bool was = timebase::g_inInterrupt;
        timebase::g_inInterrupt = true;
        const uint64_t t = PpcGuestTimebase();
        timebase::g_inInterrupt = was;
        return t;
    }

    // PM_PERF=1: every 600 retraces print the busy share of wall time (all host work: guest code, GX, audio).
    const bool perf = std::getenv("PM_PERF") != nullptr;
    clock::duration perfSlept{};
    clock::time_point perfStart = clock::now();
    uint64_t starvedPolls = 0; // PollStarved runs (PM_PERF line)
    void PerfRetrace(uint32_t n)
    {
        if (!perf || n % 600)
            return;
        std::printf("[perf] starved frame-end polls so far: %llu\n", (unsigned long long)starvedPolls);
        auto now = clock::now();
        double wall = std::chrono::duration<double, std::milli>(now - perfStart).count();
        double slept = std::chrono::duration<double, std::milli>(perfSlept).count();
        std::printf("[perf] retrace %u: busy %.1f%% (%.2f ms/retrace)\n", n, 100.0 * (wall - slept) / wall, (wall - slept) / 600.0);
        std::fflush(stdout);
        perfStart = now;
        perfSlept = {};
    }

    void RunInterrupt(const std::function<void()>& fn)
    {
        const uint32_t before = Read32(G_RESCHEDULE);
        Write32(G_RESCHEDULE, before + 1);
        timebase::g_inInterrupt = true;
        fn();
        timebase::g_inInterrupt = false;
        Write32(G_RESCHEDULE, before);
    }

    bool RunDeferred()
    {
        if (deferred.empty())
            return false;
        while (!deferred.empty())
        {
            auto fn = std::move(deferred.front());
            deferred.pop_front();
            RunInterrupt(fn);
        }
        return true;
    }

    // Due interrupt sources (VI retrace, AX frame, decrementer, deferred I/O replies), scheduler locked.
    void RunDue()
    {
        Write32(G_RESCHEDULE, Read32(G_RESCHEDULE) + 1);
        // Interrupt work must leave the scheduler lock balanced; report the source if not.
        auto checked = [](const char* what, auto&& fn) {
            uint32_t before = Read32(G_RESCHEDULE);
            timebase::g_inInterrupt = true;
            fn();
            timebase::g_inInterrupt = false;
            uint32_t after = Read32(G_RESCHEDULE);
            if (after != before)
            {
                std::fprintf(stderr, "[sched] %s changed Reschedule %d -> %d (restored)\n", what, int32_t(before), int32_t(after));
                Write32(G_RESCHEDULE, before);
            }
        };
        auto now = clock::now();
        if (now >= nextRetrace)
        {
            nextRetrace += RETRACE_PERIOD;
            if (nextRetrace < now)
                nextRetrace = now + RETRACE_PERIOD; // fell behind (load, debugger): no burst
            checked("retrace", [] { RunRetrace(); });
        }
        // Device-paced cushion: wall-clock AX frames alone kept the device queue near empty (each frame played
        // right after it was made), so one slow game frame starved the device: crackle on the Steam Deck, worst
        // in REX (forge #8). audio_out::Init queues AUDIO_LOW of silence; then one extra AX frame per pass while
        // fewer than AUDIO_LOW are queued (never a burst: guest sound threads run between frames). Wall-clock frames
        // always run, even when the device stalls (THP movies wait on AX frames); audio_out drops past 200 ms.
        // No device (PM_NO_AUDIO) or PM_AUDIO_NO_CUSHION=1: wall clock only.
        const size_t queued = audio_out::Open() && audio_out::Cushion() ? audio_out::QueuedFrames() : AUDIO_LOW;
        int axFrames = 0;
        if (now >= nextAudio)
        {
            nextAudio += AUDIO_PERIOD;
            if (nextAudio < now - std::chrono::milliseconds(50))
                nextAudio = now + AUDIO_PERIOD; // fell far behind: resync instead of bursting
            axFrames = 1;
        }
        if (queued < AUDIO_LOW)
            axFrames++;
        if (axFrames)
        {
            // PM_NO_AX=1 (rollback sync-test diagnosis): no AX frames at all, so no guest audio callbacks.
            // While rollback runs, AX frames are frame-locked (net/rollback.cpp RunSoundFrame), not wall clock.
            static const bool noAx = std::getenv("PM_NO_AX") != nullptr;
            if (!noAx && !rollback::Active() && !menulock::On()) // menu lockstep: AX per frame (rollback.cpp)
                for (int i = 0; i < axFrames; i++)
                    checked("audio", [] { audio::RunFrame(); });
        }
        // Menu lockstep (frame-locked time): alarms fire by guest time, i.e. at the first idle point of the
        // frame whose time reaches them, the same frame on every PC. By wall clock a logo or title timeout could
        // end a frame earlier on one side and the shared menus went apart (2026-11-14).
        // Only while frames run: in a scene that sleeps without running frames (REX scStrap), at boot and between
        // scenes frame time stands still and a sleeping thread never woke. No frame for 100 ms: wall clock.
        static uint64_t lastSerial = 0;
        static clock::time_point serialAt{};
        if (const uint64_t sr = timebase::FrameSerial(); sr != lastSerial)
            lastSerial = sr, serialAt = now;
        // Online lockstep scene with no frame for 3 s: leave its lockstep (frame time stands still there).
        if (menulock::On() && session::MenuLockstep() && !rollback::Active())
            session::MenuWatch(timebase::FrameSerial());
        const bool byFrame = menulock::On() && session::MenuLockstep() && now - serialAt < std::chrono::milliseconds(100);
        // Offline menu lock (PM_MENU_LOCK=1, regress): guest time is frame time, so a sleep while no frame runs never
        // came due (P+ boot stalled ~1 in 10 in OSSleepTicks during the Syringe plugin load, time frozen). No frame
        // for 100 ms: back to wall time; the next frame resumes frame time from there (never backwards).
        if (menulock::On() && !session::MenuLockstep() && now - serialAt >= std::chrono::milliseconds(100))
            timebase::EndFrameMode();
        if (decArmed && (byFrame ? InterruptTime() >= decDeadlineTb : now >= decDeadline))
        {
            decArmed = false;
            if (logSched) std::printf("[sched] decrementer fires\n");
            // DecrementerExceptionCallback(__OSException exception, OSContext* context)
            checked("decrementer", [] { GuestCall(HLE_ADDR(DecrementerExceptionCallback), { 8, Read32(OS_CURRENT_CONTEXT) }); });
        }
        while (!deferred.empty())
        {
            auto fn = std::move(deferred.front());
            deferred.pop_front();
            checked("deferred", fn);
        }
        Write32(G_RESCHEDULE, Read32(G_RESCHEDULE) - 1);
    }

    void Pump(bool block)
    {
        for (;;)
        {
            RunDue();

            if (!block || Read32(G_RUN_QUEUE_BITS) != 0)
                return;
            auto wake = (std::min)(nextRetrace, nextAudio);
            if (decArmed && decDeadline < wake)
                wake = decDeadline;
            auto t0 = clock::now();
            std::this_thread::sleep_until(wake);
            perfSlept += clock::now() - t0;
        }
    }

    // A guest frame slower than one retrace (slow present, e.g. WSLg at ~27 ms/frame) never waits on the retrace
    // queue, so the host never idles and Pump never runs: no retrace, no alarms (the gfPadSystem alarm reads the
    // pads), no AX frames. The game kept presenting with its logic frozen at the CSS (Linux regress 2026-11-15).
    // Called at the end of every frame (GXCopyDisp): when the retrace is overdue, run the due sources here as
    // interrupts of the running thread, then let the OS pick the best thread like __OSReschedule after an
    // interrupt. Normal-speed frames idle first and never get here. Off while rollback/menu lockstep own time.
    void PollStarved()
    {
        static const bool off = std::getenv("PM_POLL_STARVED") && std::atoi(std::getenv("PM_POLL_STARVED")) == 0; // A/B test
        // PM_PERF: why frame ends did not poll (every 600 frame ends).
        static uint64_t calls = 0, bailMode = 0, bailCtx = 0, bailLock = 0, bailTime = 0;
        if (perf && ++calls % 600 == 0)
        {
            std::printf("[perf] frame ends %llu: polled %llu, skipped mode %llu ctx %llu lock %llu early %llu\n",
                        (unsigned long long)calls, (unsigned long long)starvedPolls, (unsigned long long)bailMode,
                        (unsigned long long)bailCtx, (unsigned long long)bailLock, (unsigned long long)bailTime);
            std::fflush(stdout);
        }
        if (off || rollback::Active() || menulock::On())
            return void(++bailMode);
        const uint32_t cur = Read32(OS_CURRENT_THREAD);
        if (!cur || Read32(OS_CURRENT_CONTEXT) != cur)
            return void(++bailCtx); // not a plain running thread (interrupt, idle)
        if (int32_t(Read32(G_RESCHEDULE)) > 0)
            return void(++bailLock); // scheduler locked
        if (clock::now() < nextRetrace + std::chrono::milliseconds(4))
            return void(++bailTime);
        static uint64_t polls = 0;
        ++starvedPolls;
        if (++polls == 1 || logSched)
            std::printf("[sched] frame slower than a retrace: running interrupts at frame end\n");
        // One decrementer exception fires one alarm; overdue alarms queue behind each other (pad 60 Hz, sound,
        // timers), so keep going while the re-armed decrementer is already due.
        for (int k = 0; k < 16; ++k)
        {
            RunDue();
            if (!decArmed || clock::now() < decDeadline)
                break;
        }
        PPCContext c = *g_currentCtx;
        c.r3.u64 = 0; // SelectThread(yield = 0): switch only to a higher-priority ready thread
        HLE_SUB_SelectThread(c, mem::base);
    }
}

// ---- VI retrace (vi.cpp owns the callbacks) ----
namespace vi
{
    extern uint32_t retraceCount, preCallback, postCallback;
}

namespace
{
    void RunRetrace()
    {
        vi::retraceCount++;
        if (logSchedFrom > 1 && vi::retraceCount == uint32_t(logSchedFrom))
            logSched = true;
        PmArmWatchPage(vi::retraceCount);
        sched::PerfRetrace(vi::retraceCount);
        GuestCall(vi::preCallback, { vi::retraceCount });
        GuestCall(vi::postCallback, { vi::retraceCount });
        GuestCall(HLE_ADDR(OSWakeupThread), { G_RETRACE_QUEUE });
    }
}

// ---- HLE: the scheduler core (decomp OSThread.c SelectThread / __OSReschedule) ----
HLE(SelectThread)
{
    uint32_t yield = ctx.r3.u32;
    ctx.r3.u64 = 0;
    if (int32_t(Read32(G_RESCHEDULE)) > 0)
        return;
    uint32_t cur = Read32(OS_CURRENT_THREAD);
    if (Read32(OS_CURRENT_CONTEXT) != cur) // in an interrupt / idle context
        return;

    if (cur != 0)
    {
        if (running->thread == 0)
        {
            running->thread = cur; // adopt the main fiber as DefaultThread
            threads[cur] = running;
        }
        if (Read16(cur + T_STATE) == STATE_RUNNING)
        {
            if (!yield)
            {
                uint32_t bits = Read32(G_RUN_QUEUE_BITS);
                int32_t prio = bits ? __builtin_clz(bits) : 32;
                if (int32_t(Read32(cur + T_PRIORITY)) <= prio)
                    return;
            }
            Write16(cur + T_STATE, STATE_READY);
            SetRun(cur);
        }
    }

    while (Read32(G_RUN_QUEUE_BITS) == 0)
    {
        Write32(OS_CURRENT_THREAD, 0);
        Write32(OS_CURRENT_CONTEXT, G_IDLE_CONTEXT);
        sched::Pump(true);
    }

    Write32(G_RUN_QUEUE_HINT, 0);
    uint32_t bits = Read32(G_RUN_QUEUE_BITS);
    int32_t prio = __builtin_clz(bits);
    uint32_t queue = G_RUN_QUEUE + prio * 8;
    uint32_t head = Read32(queue);
    uint32_t next = Read32(head + T_NEXT);
    if (next == 0) Write32(queue + 4, 0);
    else Write32(next + T_PREV, 0);
    Write32(queue, next);
    if (next == 0)
        Write32(G_RUN_QUEUE_BITS, bits & ~(1u << (31 - prio)));
    Write32(head + T_QUEUE, 0);
    Write16(head + T_STATE, STATE_RUNNING);

    // __OSSwitchThread: OSSetCurrentThread + OSSetCurrentContext + OSLoadContext
    Write32(OS_CURRENT_THREAD, head);
    Write32(OS_CURRENT_CONTEXT, head);
    Write32(OS_CURRENT_CONTEXT_PHYS, head & 0x3FFFFFFF);
    if (logSched) std::printf("[sched] select cur=%08X -> %08X (yield=%u)\n", cur, head, yield);
    SwitchTo(head);
}

// Interrupt/exception exit paths end in OSLoadContext; the interrupted code simply continues.
HLE(OSLoadContext) {}

HLE(PPCMtdec) { sched::SetDecrementer(ctx.r3.u32); }

HLE_DECLARE_ORIG(OSCreateThread);

// OSCreateThread may reuse an OSThread whose fiber already ran: give it a fresh fiber.
HLE(OSCreateThread)
{
    uint32_t t = ctx.r3.u32;
    auto it = threads.find(t);
    if (it != threads.end() && it->second != running)
    {
        if (it->second->fiber != mainFiber)
            fiber::Delete(it->second->fiber);
        delete it->second->ctx;
        delete it->second;
        threads.erase(it);
    }
    HLE_ORIG(OSCreateThread)(ctx, base);
}

// PM_SUSPEND_LOG=1: trace OSSuspendThread/OSResumeThread (target, caller thread, lr, suspend count before).
HLE_DECLARE_ORIG(OSSuspendThread);
HLE_DECLARE_ORIG(OSResumeThread);
static const bool g_suspendLog = std::getenv("PM_SUSPEND_LOG") != nullptr;
HLE(OSSuspendThread)
{
    if (g_suspendLog)
        std::printf("[suspend] %08X by %08X lr %08X (count %d)\n", ctx.r3.u32, Read32(OS_CURRENT_THREAD), uint32_t(ctx.lr),
                    int32_t(Read32(ctx.r3.u32 + 0x2CC)));
    HLE_ORIG(OSSuspendThread)(ctx, base);
}
HLE(OSResumeThread)
{
    if (g_suspendLog)
        std::printf("[resume] %08X by %08X lr %08X (count %d)\n", ctx.r3.u32, Read32(OS_CURRENT_THREAD), uint32_t(ctx.lr),
                    int32_t(Read32(ctx.r3.u32 + 0x2CC)));
    HLE_ORIG(OSResumeThread)(ctx, base);
}

HLE_DECLARE_ORIG(OSSleepThread);

HLE(OSSleepThread)
{
    if (running)
        running->sleepCaller = uint32_t(ctx.lr);
    HLE_ORIG(OSSleepThread)(ctx, base);
}

namespace sched
{
// Online time sync (net/session.cpp): the side that runs ahead of its peer pushes its next VI retrace back a
// little, so both run the same frame at the same time (fewer rollbacks than racing ahead and rewinding).
void DelayRetrace(int us) { nextRetrace += std::chrono::microseconds(us); }
}
