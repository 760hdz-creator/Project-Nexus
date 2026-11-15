#pragma once
// Host fibers for the guest scheduler (one per OSThread). Windows fibers here; a Linux/mobile port
// adds its backend (ucontext / boost.context) behind the same four calls.
#include <cstddef>

namespace fiber
{
    using Entry = void (*)(void*);
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace fiber
{
    inline void* FromThread() { return ConvertThreadToFiber(nullptr); }
    inline void* Create(size_t stack, Entry entry, void* arg) { return CreateFiber(stack, (LPFIBER_START_ROUTINE)entry, arg); }
    inline void Switch(void* f) { SwitchToFiber(f); }
    inline void Delete(void* f) { DeleteFiber(f); }
}
#else
// POSIX: ucontext. Each fiber owns an mmap'd stack with a guard page below it. A fiber's entry never
// returns (same contract as Windows fibers, where returning ends the thread).
#include <cstdint>
#include <cstdlib>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

namespace fiber
{
    struct Fiber
    {
        ucontext_t ctx;
        void* map = nullptr; // guard page + stack (nullptr for the thread's own fiber)
        size_t mapSize = 0;
        Entry entry = nullptr;
        void* arg = nullptr;
    };
    inline thread_local Fiber* g_current = nullptr;

    inline void Trampoline(unsigned hi, unsigned lo)
    {
        Fiber* f = (Fiber*)((uintptr_t(hi) << 32) | lo);
        f->entry(f->arg);
        std::abort(); // entries never return
    }

    inline void* FromThread()
    {
        g_current = new Fiber();
        return g_current;
    }

    inline void* Create(size_t stack, Entry entry, void* arg)
    {
        const size_t page = size_t(sysconf(_SC_PAGESIZE));
        stack = (stack + page - 1) & ~(page - 1);
        auto* f = new Fiber();
        f->mapSize = stack + page;
        f->map = mmap(nullptr, f->mapSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (f->map == MAP_FAILED)
        {
            delete f;
            return nullptr;
        }
        mprotect(f->map, page, PROT_NONE); // guard: overflow faults instead of corrupting the next mapping
        f->entry = entry;
        f->arg = arg;
        getcontext(&f->ctx);
        f->ctx.uc_stack.ss_sp = (char*)f->map + page;
        f->ctx.uc_stack.ss_size = stack;
        f->ctx.uc_link = nullptr;
        makecontext(&f->ctx, (void (*)())Trampoline, 2, unsigned(uintptr_t(f) >> 32), unsigned(uintptr_t(f)));
        return f;
    }

    inline void Switch(void* to)
    {
        Fiber* prev = g_current;
        g_current = (Fiber*)to;
        swapcontext(&prev->ctx, &g_current->ctx);
    }

    inline void Delete(void* p)
    {
        auto* f = (Fiber*)p;
        if (f->map)
            munmap(f->map, f->mapSize);
        delete f;
    }
}
#endif
