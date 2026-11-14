// In-game Controls window (F1, or the launcher's "Controls..." which starts the game with PM_OPEN_CONTROLS=1):
// rebind each GameCube button / stick / trigger for players 1-4 with Aurora's profile system
// (aurora/pad.hpp: per-controller profiles, saved by Aurora and shared by Brawl, Project+ and REX).
// While it is open the game sees neutral pads (hle/pad.cpp), like the online menu.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#define TARGET_PC 1
#include <dolphin/pad.h>
#include <aurora/pad.hpp>
#include <aurora/binding.hpp>
#include "imgui.h"

namespace controls
{
namespace
{
    namespace pad = aurora::pad;
    namespace binding = aurora::binding;

    struct Row { const char* label; const char* control; bool axis; };
    const Row kRows[] = {
        { "A", "aurora.pad.a", false }, { "B", "aurora.pad.b", false }, { "X", "aurora.pad.x", false },
        { "Y", "aurora.pad.y", false }, { "Z", "aurora.pad.z", false }, { "Start", "aurora.pad.start", false },
        { "L (click: shield, air dodge)", "aurora.pad.l", false }, { "R (click)", "aurora.pad.r", false },
        { "L (analog)", "aurora.pad.trigger_l", true }, { "R (analog)", "aurora.pad.trigger_r", true },
        { "D-pad up", "aurora.pad.up", false }, { "D-pad down", "aurora.pad.down", false },
        { "D-pad left", "aurora.pad.left", false }, { "D-pad right", "aurora.pad.right", false },
        { "Control stick left/right", "aurora.pad.left_x", true }, { "Control stick up/down", "aurora.pad.left_y", true },
        { "C-stick left/right", "aurora.pad.right_x", true }, { "C-stick up/down", "aurora.pad.right_y", true },
    };

    bool g_open = false, g_first = true;
    int g_port = 0;
    int g_waitingRow = -1; // row waiting for a press (capture)

    pad::ProfileTarget Target(int port)
    {
        const auto src = pad::port_controller(uint32_t(port));
        return src != aurora::input::kInvalidSourceId ? pad::ProfileTarget::controller(src) : pad::ProfileTarget::keyboard(uint32_t(port));
    }

    std::string DeviceName(int port)
    {
        const auto src = pad::port_controller(uint32_t(port));
        if (src == aurora::input::kInvalidSourceId)
            return port == 0 ? "Keyboard" : "No controller";
        const auto id = pad::controller_identity(src);
        return id && !id->name.empty() ? id->name : "Controller";
    }

    std::string Labels(pad::ProfileTarget t, binding::ControlId c)
    {
        std::string s;
        for (const auto& b : pad::bindings_for_control(t, c))
            s += (s.empty() ? "" : ", ") + binding::input_label(b.input);
        return s.empty() ? "(none)" : s;
    }

    void StartCapture(int row)
    {
        g_waitingRow = row;
        const int port = g_port;
        binding::capture_next([row, port](const binding::PhysicalInput& in) {
            binding::PhysicalInput input = in;
            // Sticks/analog triggers: an axis moved one way binds the whole axis for sticks.
            if (kRows[row].axis && input.control.is<binding::PhysicalInput::GamepadAxis>())
            {
                auto ax = *input.control.get_if<binding::PhysicalInput::GamepadAxis>();
                const bool stick = std::string(kRows[row].control).find("_x") != std::string::npos ||
                                   std::string(kRows[row].control).find("_y") != std::string::npos;
                if (stick)
                    ax.direction = binding::PhysicalInput::GamepadAxis::Direction::Full;
                input.control = ax;
            }
            const auto id = binding::find_control(kRows[row].control);
            if (id != binding::kInvalidControlId && pad::rebind(Target(port), id, input))
            {
                pad::save_profiles();
                std::printf("[controls] P%d %s -> %s\n", port + 1, kRows[row].label, binding::input_label(input).c_str());
                std::fflush(stdout);
            }
            g_waitingRow = -1;
        });
    }
}

bool Open() { return g_open; }
void Show() { g_open = true; } // from the Settings menu (settings_overlay.cpp)

void Draw()
{
    if (g_first)
    {
        g_first = false;
        if (std::getenv("PM_OPEN_CONTROLS"))
            g_open = true;
    }
    if (!binding::capturing())
    {
        if (ImGui::IsKeyPressed(ImGuiKey_F1, false))
            g_open = !g_open;
        if (g_open && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            g_open = false;
    }
    if (!g_open)
    {
        if (binding::capturing())
            binding::cancel_capture(), g_waitingRow = -1;
        return;
    }
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
    const float s = io.DisplaySize.y / 720.f;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(620 * s, 600 * s), ImGuiCond_Appearing);
    if (!ImGui::Begin("Controls (F1 to close)", &g_open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings))
    {
        ImGui::End();
        return;
    }
    ImGui::SetWindowFontScale(s);
    for (int p = 0; p < 4; ++p)
    {
        if (p)
            ImGui::SameLine();
        char name[16];
        std::snprintf(name, sizeof(name), "Player %d", p + 1);
        if (ImGui::RadioButton(name, g_port == p) && g_waitingRow < 0)
            g_port = p;
    }
    const auto target = Target(g_port);
    ImGui::Text("Device: %s", DeviceName(g_port).c_str());
    ImGui::TextDisabled("Rebind, then press the button / move the stick you want. Saved for all three games.");
    ImGui::Separator();
    if (ImGui::BeginTable("binds", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY, ImVec2(0, -48 * s)))
    {
        ImGui::TableSetupColumn("Button", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Bound to", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 90 * s);
        for (int i = 0; i < int(std::size(kRows)); ++i)
        {
            const auto id = binding::find_control(kRows[i].control);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(kRows[i].label);
            ImGui::TableNextColumn();
            if (g_waitingRow == i)
                ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Press a button...");
            else
            {
                std::string l = id != binding::kInvalidControlId ? Labels(target, id) : "?";
                const std::string c = kRows[i].control;
                if (l == "(none)" && (c == "aurora.pad.l" || c == "aurora.pad.r"))
                    l = "deep press of the analog trigger"; // emulated click (pad settings / hle/pad.cpp)
                ImGui::TextUnformatted(l.c_str());
            }
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            ImGui::BeginDisabled(g_waitingRow >= 0 || id == binding::kInvalidControlId);
            if (ImGui::Button("Rebind", ImVec2(-1, 0)))
                StartCapture(i);
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::BeginDisabled(g_waitingRow >= 0);
    if (ImGui::Button("Reset this player to defaults"))
    {
        pad::reset_to_defaults(target);
        pad::save_profiles();
    }
    ImGui::SameLine();
    if (ImGui::Button("Done"))
        g_open = false;
    ImGui::EndDisabled();
    if (g_waitingRow >= 0)
    {
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
            binding::cancel_capture(), g_waitingRow = -1;
    }
    ImGui::End();
}
}
