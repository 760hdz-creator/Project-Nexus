// In-game Settings menu: F10 on the keyboard or L3 + R3 together on any controller (toggle). Driven by mouse,
// keyboard or controller (ImGui gamepad navigation: D-pad / stick move, A activates, B backs out or closes).
// Same settings as the launcher's Settings window, applied at once: volume (<root>/settings.ini, live gains),
// fullscreen (<root>/launcher.ini), graphics (gpu/gfx_settings.h), the Controls window (F1). While it is open the game sees neutral pads
// (hle/pad.cpp), like the other overlays.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_video.h>
#include <aurora/gfx.h>
#include "imgui.h"
#include "gpu/gfx_settings.h"

extern std::filesystem::path g_root;
namespace audio { void GetMixer(int& master, int& music, int& sfx); void SetMixer(int master, int music, int sfx); }
namespace controls { void Show(); }
namespace gxbridge { void SetWide(int mode); }

namespace settings_menu
{
namespace
{
    bool g_open = false, g_comboWasDown = false, g_focusFirst = false;
    int g_master = 100, g_music = 100, g_sfx = 100;
    bool g_fullscreen = false;
    GfxSettings g_gfx, g_gfxStart; // g_gfxStart: what this run started with (restart-only options)
    bool g_gfxLoaded = false;
    const char* const kSizes[] = { "1280x720", "1600x900", "1920x1080", "2560x1440", "3200x1800", "3840x2160" };
    const char* const kWide[] = { "fit", "wide", "stretch" };
    const char* const kWideNames[] = { "16:9 with bars", "Ultrawide (more of the stage)", "Stretched" };
    const int kMsaa[] = { 1, 4 }; // Dawn: 1 or 4 only (gfx_settings.h)
    const char* const kMsaaNames[] = { "Off", "4x" };
    const int kAniso[] = { 1, 2, 4, 8, 16 };
    const char* const kAnisoNames[] = { "Off", "2x", "4x", "8x", "16x" };
    const char* const kBackends[] = { "auto", "d3d12", "vulkan", "d3d11" };
    const char* const kBackendNames[] = { "Automatic", "Direct3D 12", "Vulkan", "Direct3D 11" };
    template <class T, size_t N> int IndexOf(const T (&a)[N], const T& v)
    {
        for (size_t i = 0; i < N; ++i)
            if (a[i] == v)
                return int(i);
        return 0;
    }

    // key=value file: the given keys replaced (or added), every other line kept.
    void UpdateIni(const std::filesystem::path& path, const std::vector<std::pair<std::string, std::string>>& kv)
    {
        std::vector<std::string> lines;
        {
            std::ifstream f(path);
            for (std::string line; std::getline(f, line);)
                lines.push_back(line);
        }
        for (const auto& [k, v] : kv)
        {
            bool found = false;
            for (auto& line : lines)
                if (line.rfind(k + "=", 0) == 0)
                    line = k + "=" + v, found = true;
            if (!found)
                lines.push_back(k + "=" + v);
        }
        std::ofstream f(path);
        for (const auto& line : lines)
            f << line << "\n";
    }

    SDL_Window* Window()
    {
        int n = 0;
        SDL_Window* w = nullptr;
        if (SDL_Window** list = SDL_GetWindows(&n))
        {
            if (n > 0)
                w = list[0];
            SDL_free(list);
        }
        return w;
    }

    // L3 + R3 held together on any opened controller.
    bool StickClickCombo()
    {
        int n = 0;
        bool down = false;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&n))
        {
            for (int i = 0; i < n && !down; ++i)
                if (SDL_Gamepad* g = SDL_GetGamepadFromID(ids[i]))
                    down = SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_LEFT_STICK) && SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
            SDL_free(ids);
        }
        return down;
    }

    void Toggle()
    {
        g_open = !g_open;
        if (g_open)
        {
            audio::GetMixer(g_master, g_music, g_sfx);
            if (SDL_Window* w = Window())
                g_fullscreen = (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) != 0;
            g_focusFirst = true;
            if (!g_gfxLoaded)
                g_gfx.Load(g_root / "settings.ini"), g_gfxStart = g_gfx, g_gfxLoaded = true;
        }
        std::printf("[settings] menu %s\n", g_open ? "opened" : "closed");
        std::fflush(stdout);
    }
}

bool Open() { return g_open; }

void Draw()
{
    const bool combo = StickClickCombo();
    if ((combo && !g_comboWasDown) || ImGui::IsKeyPressed(ImGuiKey_F10, false))
        Toggle();
    g_comboWasDown = combo;
    if (!g_open)
        return;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
    const float s = io.DisplaySize.y / 720.f;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(460 * s, 0), ImGuiCond_Appearing);
    bool keep = true;
    if (!ImGui::Begin("Settings (F10 or L3+R3)", &keep, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                                         ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::End();
        return;
    }
    ImGui::SetWindowFontScale(s);
    if (g_focusFirst)
        ImGui::SetKeyboardFocusHere(), g_focusFirst = false; // controller lands on the first slider
    ImGui::TextUnformatted("Volume");
    ImGui::Separator();
    bool mix = false;
    ImGui::PushItemWidth(-1);
    ImGui::TextUnformatted("Master");
    mix |= ImGui::SliderInt("##master", &g_master, 0, 100, "%d%%");
    ImGui::TextUnformatted("Music");
    mix |= ImGui::SliderInt("##music", &g_music, 0, 100, "%d%%");
    ImGui::TextUnformatted("Sound effects and voices");
    mix |= ImGui::SliderInt("##sfx", &g_sfx, 0, 100, "%d%%");
    ImGui::PopItemWidth();
    if (ImGui::Button("Reset to 100%"))
        g_master = g_music = g_sfx = 100, mix = true;
    if (mix)
    {
        audio::SetMixer(g_master, g_music, g_sfx);
        UpdateIni(g_root / "settings.ini", { { "master", std::to_string(g_master) }, { "music", std::to_string(g_music) },
                                             { "sfx", std::to_string(g_sfx) } });
    }
    ImGui::TextDisabled("Only your own speakers change (also online).");
    ImGui::Spacing();
    ImGui::TextUnformatted("Display");
    ImGui::Separator();
    if (ImGui::Checkbox("Fullscreen", &g_fullscreen))
    {
        if (SDL_Window* w = Window())
            SDL_SetWindowFullscreen(w, g_fullscreen);
        UpdateIni(g_root / "launcher.ini", { { "fullscreen", g_fullscreen ? "1" : "0" } });
    }
    ImGui::Spacing();
    ImGui::TextUnformatted("Graphics");
    ImGui::Separator();
    {
        ImGui::PushItemWidth(220 * s);
        // Window size = render resolution (the game draws at the window's pixel size; fullscreen = the display's).
        char cur[24];
        std::snprintf(cur, sizeof(cur), "%dx%d", g_gfx.width, g_gfx.height);
        ImGui::BeginDisabled(g_fullscreen);
        if (ImGui::BeginCombo("Window resolution", cur))
        {
            for (const char* sz : kSizes)
                if (ImGui::Selectable(sz, std::string(sz) == cur))
                {
                    std::sscanf(sz, "%dx%d", &g_gfx.width, &g_gfx.height);
                    if (SDL_Window* w = Window())
                    {
                        SDL_SetWindowSize(w, g_gfx.width, g_gfx.height);
                        SDL_SetWindowPosition(w, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
                    }
                    UpdateIni(g_root / "settings.ini", { { "window_size", sz } });
                }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (ImGui::Checkbox("VSync", &g_gfx.vsync))
        {
            aurora_enable_vsync(g_gfx.vsync);
            UpdateIni(g_root / "settings.ini", { { "gfx_vsync", g_gfx.vsync ? "1" : "0" } });
        }
        int wide = g_gfx.wide == "wide" ? 1 : g_gfx.wide == "stretch" ? 2 : 0;
        if (ImGui::Combo("Wide screens", &wide, kWideNames, 3))
        {
            g_gfx.wide = kWide[wide];
            gxbridge::SetWide(wide);
            UpdateIni(g_root / "settings.ini", { { "gfx_wide", g_gfx.wide } });
        }
        int m = IndexOf(kMsaa, g_gfx.msaa);
        if (ImGui::Combo("Anti-aliasing (MSAA)", &m, kMsaaNames, 2))
            g_gfx.msaa = kMsaa[m], UpdateIni(g_root / "settings.ini", { { "gfx_msaa", std::to_string(g_gfx.msaa) } });
        int a = IndexOf(kAniso, g_gfx.aniso);
        if (ImGui::Combo("Anisotropic filtering", &a, kAnisoNames, 5))
            g_gfx.aniso = kAniso[a], UpdateIni(g_root / "settings.ini", { { "gfx_aniso", std::to_string(g_gfx.aniso) } });
        int b = 0;
        for (int i = 0; i < 4; ++i)
            if (g_gfx.backend == kBackends[i])
                b = i;
        if (ImGui::Combo("Graphics API", &b, kBackendNames, 4))
            g_gfx.backend = kBackends[b], UpdateIni(g_root / "settings.ini", { { "gfx_backend", g_gfx.backend } });
        ImGui::PopItemWidth();
        if (g_gfx.msaa != g_gfxStart.msaa || g_gfx.aniso != g_gfxStart.aniso || g_gfx.backend != g_gfxStart.backend)
            ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Anti-aliasing, filtering and API apply after a restart.");
    }
    ImGui::Spacing();
    ImGui::TextUnformatted("Controls");
    ImGui::Separator();
    if (ImGui::Button("Rebind controls (F1)..."))
        controls::Show(), keep = false;
    ImGui::Spacing();
    ImGui::Separator();
    if (ImGui::Button("Resume"))
        keep = false;
    ImGui::SameLine();
    if (ImGui::Button("Quit game"))
    {
        std::printf("[settings] quit from the menu\n");
        std::fflush(stdout);
        SDL_Event e{};
        e.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&e);
        keep = false;
    }
    // B on the controller / Escape with nothing being edited closes the menu.
    if (!ImGui::IsAnyItemActive() && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        keep = false;
    ImGui::End();
    if (!keep)
        Toggle();
}
}
