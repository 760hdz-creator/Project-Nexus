#pragma once
#include <cstdint>

// Host-side Gecko codehandler for the Project+ code lists (docs/design_projectplus.md, "Codehandler facts").
// No-ops unless built with PM_PPLUS.
namespace gecko
{
    void Install();              // register the engine as the guest codehandler (0x800018A8)
    void OnRetraceHookSlot();    // end of VISetNextFrameBuffer (Hooktype VBI slot @801E9A2C)
    void OnAxHookSlot();         // end of __AXNextFrame (Hooktype AX slot @80200984)
}

// os_module.cpp: a console address inside a linked module's heap image -> its pre-linked home.
bool ModuleHeapToHome(uint32_t addr, uint32_t& home, bool& exec);
