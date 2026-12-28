// Aurora's SDL3 PAD layer for the PAD HLE (pad.cpp): gamepads with remappable profiles plus
// default keyboard bindings for port 1. Separate file: Aurora's pad headers need TARGET_PC and
// define PAD_* macros that clash with pad.cpp.
#define TARGET_PC 1
#include <dolphin/pad.h>
#include <aurora/pad.hpp>
#include <aurora/binding.hpp>
#include <SDL3/SDL_scancode.h>
#include <SDL3/SDL_joystick.h>
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_timer.h>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace gxbridge { bool Ready(); }

namespace
{
    // Port 1 keyboard: WASD stick, numpad C-stick, arrows D-pad, J/K/L/Space = A/B/X/Y,
    // I = Z, Q/E = L/R, Enter = Start.
    void SetKeyboardDefaults()
    {
        using namespace aurora::binding;
        std::vector<Binding> v;
        auto key = [&](SDL_Scancode sc, const char* control, float scale = 1.f) {
            Binding b;
            b.input.control = PhysicalInput::Key{ sc };
            b.target = find_control(control);
            b.scale = scale;
            if (b.target != kInvalidControlId)
                v.push_back(b);
        };
        key(SDL_SCANCODE_J, "aurora.pad.a"); key(SDL_SCANCODE_K, "aurora.pad.b");
        key(SDL_SCANCODE_L, "aurora.pad.x"); key(SDL_SCANCODE_SPACE, "aurora.pad.y");
        key(SDL_SCANCODE_I, "aurora.pad.z"); key(SDL_SCANCODE_RETURN, "aurora.pad.start");
        key(SDL_SCANCODE_Q, "aurora.pad.l"); key(SDL_SCANCODE_E, "aurora.pad.r");
        key(SDL_SCANCODE_UP, "aurora.pad.up"); key(SDL_SCANCODE_DOWN, "aurora.pad.down");
        key(SDL_SCANCODE_LEFT, "aurora.pad.left"); key(SDL_SCANCODE_RIGHT, "aurora.pad.right");
        key(SDL_SCANCODE_D, "aurora.pad.left_x"); key(SDL_SCANCODE_A, "aurora.pad.left_x", -1.f);
        key(SDL_SCANCODE_W, "aurora.pad.left_y"); key(SDL_SCANCODE_S, "aurora.pad.left_y", -1.f);
        key(SDL_SCANCODE_KP_6, "aurora.pad.right_x"); key(SDL_SCANCODE_KP_4, "aurora.pad.right_x", -1.f);
        key(SDL_SCANCODE_KP_8, "aurora.pad.right_y"); key(SDL_SCANCODE_KP_2, "aurora.pad.right_y", -1.f);
        aurora::pad::set_default_keyboard_bindings(0, std::move(v));
    }
}

// Reads all four ports into status4 (PADStatus[4]); false until Aurora's window exists.
bool PmPadReadAurora(void* status4)
{
    static_assert(sizeof(PADStatus) == 16);
    if (!gxbridge::Ready())
        return false;
    static bool init = false;
    if (!init)
    {
        // Test hook: PM_TEST_VIRTUAL_PADS=<n> attaches n SDL virtual gamepads (multi-controller check
        // without the hardware; see the "[pad] ports:" line).
        if (const char* v = std::getenv("PM_TEST_VIRTUAL_PADS"))
            for (int i = 0, n = std::atoi(v); i < n && i < 4; ++i)
            {
                SDL_VirtualJoystickDesc desc;
                SDL_INIT_INTERFACE(&desc);
                desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
                desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
                desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
                desc.name = "Virtual test pad";
                if (!SDL_AttachVirtualJoystick(&desc))
                    std::printf("[pad] virtual pad %d: %s\n", i, SDL_GetError());
            }
        PADInit();
        SetKeyboardDefaults();
        // Aurora starts ports 2-4 as "none" (only port 1 auto-assigns), so a second controller or the
        // GameCube adapter's ports 2-4 never reached the game and the Controls window could not bind
        // them. Nothing in Nexus sets a port to "none" on purpose: auto-assign every empty port.
        for (uint32_t p = 1; p < 4; ++p)
            if (aurora::pad::port_preference(p).state == aurora::pad::PortAssignment::None)
                aurora::pad::set_port_auto(p);
        init = true;
    }
    // Test hook: PM_TEST_TAPS=1 (with PM_TEST_VIRTUAL_PADS=1) presses and lets go of A between two event polls, every
    // 30 reads, and counts how many of those taps the game's pad data shows.
    static const bool taps = std::getenv("PM_TEST_TAPS") != nullptr;
    static uint32_t reads = 0, sent = 0, seen = 0;
    static bool wasDown = false;
    if (taps && ++reads > 120 && reads % 30 == 0)
        if (int n = 0; SDL_JoystickID* ids = SDL_GetJoysticks(&n))
        {
            for (bool down : { true, false })
            {
                SDL_Event e{};
                e.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
                e.gbutton.timestamp = SDL_GetTicksNS();
                e.gbutton.which = ids[n - 1];
                e.gbutton.button = SDL_GAMEPAD_BUTTON_SOUTH;
                e.gbutton.down = down;
                SDL_PushEvent(&e);
            }
            sent++;
            SDL_free(ids);
        }
    PADRead(static_cast<PADStatus*>(status4));
    if (taps)
    {
        bool down = false;
        for (uint32_t p = 0; p < 4; ++p)
            down |= (static_cast<PADStatus*>(status4)[p].button & PAD_BUTTON_A) != 0;
        seen += down && !wasDown;
        wasDown = down;
        if (reads % 300 == 299)
            std::printf("[pad] test taps: %u sent, %u seen by the game\n", sent, seen), std::fflush(stdout);
    }
    // Log the controller on each port whenever the assignment changes (Collect logs).
    static aurora::input::SourceId last[4] = { 1, 1, 1, 1 };
    bool changed = false;
    for (uint32_t p = 0; p < 4; ++p)
    {
        const auto src = aurora::pad::port_controller(p);
        changed |= src != last[p];
        last[p] = src;
    }
    if (changed)
    {
        std::printf("[pad] ports:");
        for (uint32_t p = 0; p < 4; ++p)
        {
            const auto id = last[p] ? aurora::pad::controller_identity(last[p]) : std::nullopt;
            std::printf(" P%u=%s", p + 1, !last[p] ? "-" : id ? id->name.c_str() : "?");
        }
        std::printf("\n");
        std::fflush(stdout);
    }
    return true;
}
