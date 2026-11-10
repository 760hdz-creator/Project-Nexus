#pragma once
#include <cstdint>
#include <initializer_list>
#include "ppc_recomp_shared.h"

// Interrupt-time guest calls (VI/AX/DVD/alarm callbacks) run on their own guest stack at the
// top of the module-home region (unused above 0x82F23000).
constexpr uint32_t GUEST_IRQ_STACK_TOP = 0x82FFFF00;

extern PPCContext* g_currentCtx; // context of the guest thread that is running

// Call guest function `addr` with integer args in r3.. ; returns r3. Uses a copy of the current
// thread's context (SDA bases r2/r13, GQRs) with the interrupt stack.
uint32_t GuestCall(uint32_t addr, std::initializer_list<uint32_t> args);
