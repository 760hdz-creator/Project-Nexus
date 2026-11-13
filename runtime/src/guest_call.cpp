#include "guest_call.h"
#include "memory.h"

PPCContext* g_currentCtx = nullptr;

uint32_t GuestCall(uint32_t addr, std::initializer_list<uint32_t> args)
{
    if (addr == 0)
        return 0;
    static int depth = 0;
    PPCContext c = *g_currentCtx;
    c.r1.u64 = GUEST_IRQ_STACK_TOP - 0x10000 * depth - 0x100; // nested interrupt calls get their own slice
    c.lr = 0;
    PPCRegister* regs[] = { &c.r3, &c.r4, &c.r5, &c.r6, &c.r7, &c.r8, &c.r9, &c.r10 };
    size_t i = 0;
    for (uint32_t a : args)
        regs[i++]->u64 = a;
    depth++;
    const uint32_t hostCsr = c.fpscr.getcsr();
    c.fpscr.setcsr(c.fpscr.csr); // host FP mode = the copied context's cached one (see scheduler SwitchTo)
    (PPC_LOOKUP_FUNC(mem::base, addr))(c, mem::base);
    c.fpscr.setcsr(hostCsr);
    depth--;
    return c.r3.u32;
}
