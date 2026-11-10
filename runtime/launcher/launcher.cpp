// Project M launcher: pick a game version (Brawl, Project+, REX) and start its runtime build.
// SDL3 + Dear ImGui (both from the Aurora build). The game's stdout/stderr go to logs/<id>.log;
// while it runs the launcher hides, and it comes back when the game closes (with the exit code
// if it crashed). Settings persist in launcher.ini next to the repo root.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "icon_rgba.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace
{
    struct Version
    {
        const char* id;
        const char* name;
        const char* desc;
        const char* buildDir; // runtime/<buildDir>/projectm(.exe)
        const char* image;    // assets/<image>.elf (prelinked game image)
        const char* data;     // game/mod files under the root
        const char* dataLabel;
    };

    const Version kVersions[] = {
        { "brawl", "Super Smash Bros. Brawl", "The original game (USA, Rev 2).",
          "build", "brawl", "Disc/DATA", "the extracted disc (Disc/DATA)" },
        { "pplus", "Project+ v3.2.1", "Competitive Brawl mod, built in natively.",
          "build_pplus", "pplus", "Project+.v3.2.1.Wii", "the Project+ v3.2.1 Wii package" },
        { "rex", "Super Smash REX 0\xC2\xBD", "Project+ based mod with new fighters. Port in progress.",
          "build_rex", "rex", "REX Release 0\xC2\xBD Hotfix 1 - Wii", "the REX Wii package" },
    };
    constexpr int kCount = int(sizeof(kVersions) / sizeof(kVersions[0]));

#ifdef _WIN32
    constexpr const char* kExeName = "projectm.exe";
#else
    constexpr const char* kExeName = "projectm";
#endif

    fs::path root;

    fs::path ExePath(const Version& v) { return root / "runtime" / v.buildDir / kExeName; }

    // Empty when playable, else what is missing.
    std::string Missing(const Version& v)
    {
        if (!fs::exists(root / fs::u8path(v.data)))
            return std::string("Needs ") + v.dataLabel + ".";
        if (!fs::exists(root / "assets" / (std::string(v.image) + ".elf")) || !fs::exists(ExePath(v)))
            return "Not built yet.";
        return {};
    }

    fs::path FindRoot()
    {
        fs::path base = fs::u8path(SDL_GetBasePath() ? SDL_GetBasePath() : ".");
        for (fs::path p = base; !p.empty() && p != p.parent_path(); p = p.parent_path())
            if (fs::exists(p / "runtime") && fs::exists(p / "tools"))
                return p;
        return base;
    }

    struct Settings
    {
        int selected = 0;
        bool fullscreen = false;
        bool sound = true;
    } settings;

    void LoadSettings()
    {
        std::ifstream f(root / "launcher.ini");
        std::string line;
        while (std::getline(f, line))
        {
            size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            std::string k = line.substr(0, eq), val = line.substr(eq + 1);
            if (k == "version")
                for (int i = 0; i < kCount; i++)
                    if (val == kVersions[i].id)
                        settings.selected = i;
            if (k == "fullscreen")
                settings.fullscreen = val == "1";
            if (k == "sound")
                settings.sound = val == "1";
        }
    }

    void SaveSettings()
    {
        std::ofstream f(root / "launcher.ini");
        f << "version=" << kVersions[settings.selected].id << "\nfullscreen=" << settings.fullscreen
          << "\nsound=" << settings.sound << "\n";
    }

    void SetEnv(const char* name, const char* value) // value nullptr = unset
    {
#ifdef _WIN32
        SetEnvironmentVariableA(name, value);
#else
        if (value)
            setenv(name, value, 1);
        else
            unsetenv(name);
#endif
    }

    // Running game (one at a time).
#ifdef _WIN32
    HANDLE gameProcess = nullptr;
#else
    SDL_Process* gameProcess = nullptr;
#endif
    int runningIndex = -1;

    bool Launch(int index, std::string& err)
    {
        const Version& v = kVersions[index];
        fs::create_directories(root / "logs");
        fs::path log = root / "logs" / (std::string(v.id) + ".log");
        fs::path exe = ExePath(v);
        SetEnv("PM_WATCHDOG", "0"); // the runtime's default is a 15 s debug timer
        SetEnv("PM_FULLSCREEN", settings.fullscreen ? "1" : nullptr);
        SetEnv("PM_NO_AUDIO", settings.sound ? nullptr : "1");
#ifdef _WIN32
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + exe.wstring() + L"\"";
        BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
            exe.parent_path().c_str(), &si, &pi);
        if (out != INVALID_HANDLE_VALUE)
            CloseHandle(out);
        if (!ok)
        {
            err = "Could not start " + exe.string() + " (error " + std::to_string(GetLastError()) + ").";
            return false;
        }
        CloseHandle(pi.hThread);
        gameProcess = pi.hProcess;
#else
        std::string exeStr = exe.string();
        const char* args[] = { exeStr.c_str(), nullptr };
        gameProcess = SDL_CreateProcess(args, false);
        if (!gameProcess)
        {
            err = std::string("Could not start the game: ") + SDL_GetError();
            return false;
        }
#endif
        runningIndex = index;
        return true;
    }

    // True once the game has exited; code receives its exit code.
    bool GameExited(int& code)
    {
#ifdef _WIN32
        if (WaitForSingleObject(gameProcess, 0) != WAIT_OBJECT_0)
            return false;
        DWORD c = 0;
        GetExitCodeProcess(gameProcess, &c);
        CloseHandle(gameProcess);
        code = int(c);
#else
        if (!SDL_WaitProcess(gameProcess, false, &code))
            return false;
        SDL_DestroyProcess(gameProcess);
#endif
        gameProcess = nullptr;
        return true;
    }

    void ApplyStyle(float scale)
    {
        ImGui::StyleColorsDark();
        ImGuiStyle& s = ImGui::GetStyle();
        s.WindowPadding = ImVec2(24, 20);
        s.FramePadding = ImVec2(12, 7);
        s.ItemSpacing = ImVec2(10, 10);
        s.FrameRounding = s.GrabRounding = 6;
        s.WindowRounding = 0;
        ImVec4* c = s.Colors;
        c[ImGuiCol_WindowBg] = ImVec4(0.075f, 0.08f, 0.10f, 1);
        c[ImGuiCol_Header] = ImVec4(0.16f, 0.30f, 0.55f, 0.85f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.18f, 0.24f, 0.36f, 1);
        c[ImGuiCol_HeaderActive] = ImVec4(0.20f, 0.36f, 0.62f, 1);
        c[ImGuiCol_Button] = ImVec4(0.18f, 0.40f, 0.78f, 1);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.24f, 0.48f, 0.88f, 1);
        c[ImGuiCol_ButtonActive] = ImVec4(0.14f, 0.34f, 0.70f, 1);
        c[ImGuiCol_FrameBg] = ImVec4(0.14f, 0.15f, 0.19f, 1);
        c[ImGuiCol_CheckMark] = ImVec4(0.45f, 0.70f, 1.0f, 1);
        s.ScaleAllSizes(scale);
    }

    ImFont* LoadFont(float px)
    {
        ImGuiIO& io = ImGui::GetIO();
#ifdef _WIN32
        if (fs::exists("C:/Windows/Fonts/segoeui.ttf"))
            return io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/segoeui.ttf", px);
#endif
        ImFontConfig cfg;
        cfg.SizePixels = px;
        return io.Fonts->AddFontDefault(&cfg);
    }
}

int main(int argc, char** argv)
{
    // --play <id>: start that version straight away (desktop shortcuts); the launcher shows
    // only if it fails or the game crashes.
    int playIndex = -1;
    for (int i = 1; i + 1 < argc; i++)
        if (std::string(argv[i]) == "--play")
            for (int v = 0; v < kCount; v++)
                if (std::string(argv[i + 1]) == kVersions[v].id)
                    playIndex = v;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
        return 1;
    root = FindRoot();
    LoadSettings();

    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (scale <= 0)
        scale = 1;
    SDL_Window* window = SDL_CreateWindow("Project M", int(640 * scale), int(560 * scale), SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
    if (!renderer)
        return 1;
    SDL_SetRenderVSync(renderer, 1);
    if (SDL_Surface* icon = SDL_CreateSurfaceFrom(int(kIconWidth), int(kIconHeight), SDL_PIXELFORMAT_RGBA32,
            const_cast<uint8_t*>(kIconRGBA), int(kIconWidth * 4)))
    {
        SDL_SetWindowIcon(window, icon);
        SDL_DestroySurface(icon);
    }
    std::string status;
    bool statusError = false;
    if (playIndex >= 0)
    {
        settings.selected = playIndex;
        std::string missing = Missing(kVersions[playIndex]);
        if (!missing.empty())
            status = std::string(kVersions[playIndex].name) + ": " + missing, statusError = true;
        else if (!Launch(playIndex, status))
            statusError = true;
    }
    if (!gameProcess)
        SDL_ShowWindow(window);

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ApplyStyle(scale);
    ImFont* body = LoadFont(18 * scale);
    ImFont* title = LoadFont(30 * scale);
    ImFont* cardTitle = LoadFont(22 * scale);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    bool running = true;
    while (running)
    {
        if (gameProcess)
        {
            int code = 0;
            if (!GameExited(code))
            {
                SDL_Delay(100);
                SDL_Event e;
                while (SDL_PollEvent(&e)) {} // keep the (hidden) window responsive
                continue;
            }
            const Version& v = kVersions[runningIndex];
            if (code == 0)
                status.clear(), statusError = false;
            else
            {
                status = std::string(v.name) + " stopped with code " + std::to_string(code) + ". Log: logs/" + v.id + ".log";
                statusError = true;
            }
            SDL_ShowWindow(window);
            SDL_RaiseWindow(window);
        }

        SDL_Event e;
        while (SDL_PollEvent(&e))
        {
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT || (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && e.window.windowID == SDL_GetWindowID(window)))
                running = false;
        }
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)
        {
            SDL_Delay(50);
            continue;
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("##launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);

        ImGui::PushFont(title);
        ImGui::TextUnformatted("Project M");
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.62f, 0.66f, 0.74f, 1));
        ImGui::TextUnformatted("Choose a version to play");
        ImGui::PopStyleColor();
        ImGui::Spacing();

        bool launchNow = false;
        const float pad = 14 * scale;
        const float cardH = cardTitle->FontSize + body->FontSize * 2 + pad * 2 + 6 * scale;
        for (int i = 0; i < kCount; i++)
        {
            const Version& v = kVersions[i];
            std::string missing = Missing(v);
            ImGui::PushID(i);
            ImVec2 p = ImGui::GetCursorScreenPos();
            float w = ImGui::GetContentRegionAvail().x;
            if (ImGui::Selectable("##card", settings.selected == i, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(w, cardH)))
            {
                settings.selected = i;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && missing.empty())
                    launchNow = true;
            }
            if (ImGui::IsItemFocused())
                settings.selected = i; // keyboard / gamepad navigation
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p, ImVec2(p.x + 4 * scale, p.y + cardH), missing.empty() ? IM_COL32(80, 160, 255, 255) : IM_COL32(90, 95, 110, 255));
            float y = p.y + pad;
            dl->AddText(cardTitle, cardTitle->FontSize, ImVec2(p.x + pad + 4 * scale, y), missing.empty() ? IM_COL32(240, 243, 250, 255) : IM_COL32(150, 155, 168, 255), v.name);
            y += cardTitle->FontSize + 2 * scale;
            dl->AddText(body, body->FontSize, ImVec2(p.x + pad + 4 * scale, y), IM_COL32(170, 176, 190, 255), v.desc);
            y += body->FontSize + 2 * scale;
            dl->AddText(body, body->FontSize, ImVec2(p.x + pad + 4 * scale, y),
                missing.empty() ? IM_COL32(110, 210, 140, 255) : IM_COL32(230, 175, 90, 255), missing.empty() ? "Ready" : missing.c_str());
            ImGui::PopID();
        }

        ImGui::Spacing();
        ImGui::Checkbox("Fullscreen", &settings.fullscreen);
        ImGui::SameLine(0, 24 * scale);
        ImGui::Checkbox("Sound", &settings.sound);

        const Version& sel = kVersions[settings.selected];
        bool ready = Missing(sel).empty();
        ImGui::Spacing();
        ImGui::BeginDisabled(!ready);
        ImGui::PushFont(cardTitle);
        if (ImGui::Button("Play", ImVec2(160 * scale, 0)))
            launchNow = true;
        ImGui::PopFont();
        ImGui::EndDisabled();
        if (ready && ImGui::IsKeyPressed(ImGuiKey_Enter, false) && !ImGui::IsAnyItemActive())
            launchNow = true;
        if (!status.empty())
        {
            ImGui::SameLine(0, 16 * scale);
            ImGui::PushStyleColor(ImGuiCol_Text, statusError ? ImVec4(1, 0.55f, 0.45f, 1) : ImVec4(0.62f, 0.66f, 0.74f, 1));
            ImGui::AlignTextToFramePadding();
            ImGui::TextWrapped("%s", status.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::End();

        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 19, 20, 26, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);

        if (launchNow && ready)
        {
            SaveSettings();
            std::string err;
            if (Launch(settings.selected, err))
            {
                status.clear();
                SDL_HideWindow(window);
            }
            else
            {
                status = err;
                statusError = true;
            }
        }
    }

    SaveSettings();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
