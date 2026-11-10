// GameCube controller (PAD) without SI: XInput pad 0 -> port 1. PAD functions are unnamed in the
// decomp; identified by their callers in gfPadSystem:
//   fn_80215E68 PADInit (gfPadSystem ctor), fn_80215FC4 PADRead (updateLowGC),
//   fn_80215C54 PADReset, fn_802162A4 PADControlMotor (motor functions).
// PM_AUTOPRESS=1 taps A once a second (headless testing through prompts).
// TODO(input): SDL3 gamepads (PlayStation/Switch/GC adapter), keyboard, remapping.
#include <cstdlib>
#include "ppc_recomp_shared.h"
#include "../memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xinput.h>
#pragma comment(lib, "xinput.lib")

namespace
{
    // PADStatus (12 bytes): button u16, stickX/Y s8, substickX/Y s8, triggerL/R u8, analogA/B u8, err s8
    constexpr uint16_t PAD_LEFT = 0x0001, PAD_RIGHT = 0x0002, PAD_DOWN = 0x0004, PAD_UP = 0x0008;
    constexpr uint16_t PAD_Z = 0x0010, PAD_R = 0x0020, PAD_L = 0x0040, PAD_A = 0x0100, PAD_B = 0x0200;
    constexpr uint16_t PAD_X = 0x0400, PAD_Y = 0x0800, PAD_START = 0x1000, PAD_USE_ORIGIN = 0x0080;
    constexpr int8_t PAD_ERR_NONE = 0, PAD_ERR_NO_CONTROLLER = -1;

    bool autoPress = std::getenv("PM_AUTOPRESS") != nullptr;
    uint32_t readCount = 0;

    int8_t Axis(SHORT v) { return int8_t(int32_t(v) * 100 / 32767); }

    void Fill(uint32_t s, int port)
    {
        memset(mem::Host(s), 0, 12);
        uint16_t buttons = 0;
        int8_t sx = 0, sy = 0, cx = 0, cy = 0;
        uint8_t tl = 0, tr = 0;
        bool connected = false;

        XINPUT_STATE xs{};
        if (XInputGetState(port, &xs) == ERROR_SUCCESS)
        {
            connected = true;
            const auto& g = xs.Gamepad;
            if (g.wButtons & XINPUT_GAMEPAD_A) buttons |= PAD_A;
            if (g.wButtons & XINPUT_GAMEPAD_B) buttons |= PAD_B;
            if (g.wButtons & XINPUT_GAMEPAD_X) buttons |= PAD_X;
            if (g.wButtons & XINPUT_GAMEPAD_Y) buttons |= PAD_Y;
            if (g.wButtons & XINPUT_GAMEPAD_START) buttons |= PAD_START;
            if (g.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) buttons |= PAD_Z;
            if (g.wButtons & XINPUT_GAMEPAD_DPAD_UP) buttons |= PAD_UP;
            if (g.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) buttons |= PAD_DOWN;
            if (g.wButtons & XINPUT_GAMEPAD_DPAD_LEFT) buttons |= PAD_LEFT;
            if (g.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) buttons |= PAD_RIGHT;
            sx = Axis(g.sThumbLX); sy = Axis(g.sThumbLY);
            cx = Axis(g.sThumbRX); cy = Axis(g.sThumbRY);
            tl = g.bLeftTrigger; tr = g.bRightTrigger;
            if (tl > 200) buttons |= PAD_L;
            if (tr > 200) buttons |= PAD_R;
        }
        if (port == 0 && autoPress)
        {
            connected = true;
            if (readCount % 60 < 3)
                buttons |= PAD_A;
        }

        uint8_t* p = mem::Host(s);
        if (!connected)
        {
            p[10] = uint8_t(PAD_ERR_NO_CONTROLLER);
            return;
        }
        mem::Write16(s, buttons | PAD_USE_ORIGIN);
        p[2] = uint8_t(sx); p[3] = uint8_t(sy); p[4] = uint8_t(cx); p[5] = uint8_t(cy);
        p[6] = tl; p[7] = tr;
        p[10] = uint8_t(PAD_ERR_NONE);
    }
}

PPC_FUNC(sub_80215E68) { ctx.r3.u64 = 1; }   // PADInit
PPC_FUNC(sub_80215C54) { ctx.r3.u64 = 1; }   // PADReset(mask)
PPC_FUNC(sub_802162A4) {}                     // PADControlMotor(chan, cmd)

// PADRead(PADStatus status[4])
PPC_FUNC(sub_80215FC4)
{
    uint32_t s = ctx.r3.u32;
    readCount++;
    for (int port = 0; port < 4; port++)
        Fill(s + port * 12, port);
    ctx.r3.u64 = 0;
}
