// Aurora's SDL3 PAD layer for the PAD HLE (pad.cpp): gamepads with remappable profiles plus
// default keyboard bindings for port 1. Separate file: Aurora's pad headers need TARGET_PC and
// define PAD_* macros that clash with pad.cpp.
#define TARGET_PC 1
#include <dolphin/pad.h>
#include <aurora/pad.hpp>
#include <aurora/binding.hpp>
#include <SDL3/SDL_scancode.h>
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
        PADInit();
        SetKeyboardDefaults();
        init = true;
    }
    PADRead(static_cast<PADStatus*>(status4));
    return true;
}
