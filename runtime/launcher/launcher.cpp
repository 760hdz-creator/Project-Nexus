// Project Nexus launcher: pick a game version (Brawl, Project+, REX) and start its runtime build.
// SDL3 + Dear ImGui (both from the Aurora build). The game's stdout/stderr go to logs/<id>.log;
// while it runs the launcher hides, and it comes back when the game closes (with the exit code
// if it crashed). Settings persist in launcher.ini next to the repo root. Background art:
// runtime/res/launcher_bg.jpg (local, not in git); without it the panel is plain.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "../src/gc_adapter.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "icon_rgba.h"
#include "../src/net/lobby_client.h" // Windows: winsock2.h before updater.h's windows.h
#include "../src/net/room_ui.h"
#include "../src/gpu/gfx_settings.h"
#include "../netrelay/log_privacy.h"
#include "updater.h"

#include <algorithm>
#include <cerrno>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <thread>
#include <fstream>
#include <string>
#include <vector>

// stb_image / stb_image_resize (public domain, from Aurora's Tracy dependency): background art.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#include "stb_image.h"
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include "steam_shortcut.h"
#undef small // rpcndr.h macro; clashes with fonts.small
#else
#include <csignal>
#include <fcntl.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include "steam_shortcut.h"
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
        const char* modDir;   // mod folder on the SD (holds pf/); nullptr = vanilla
    };

    // Build dirs match tools/nexus_build.py: Windows build*, Linux build_linux* (one tree can hold both).
#ifdef _WIN32
#define PM_BUILD_DIR "build"
#else
#define PM_BUILD_DIR "build_linux"
#endif
    const Version kVersions[] = {
        { "brawl", "Super Smash Bros. Brawl", "The original game (USA, Rev 2).",
          PM_BUILD_DIR, "brawl", "Disc/DATA", "the extracted disc (Disc/DATA)", nullptr },
        { "pplus", "Project+ v3.2.1", "Competitive Brawl mod, built in natively.",
          PM_BUILD_DIR "_pplus", "pplus", "Project+.v3.2.1.Wii/Project+ v3.2.1 (Wii)", "your Project+ v3.2.1 (Wii) download", "Project+" },
        { "rex", "Super Smash REX 0\xC2\xBD", "Project+ based mod with new fighters. Port in progress.",
          PM_BUILD_DIR "_rex", "rex", "REX Release 0\xC2\xBD Hotfix 1 - Wii/REX Release 0\xC2\xBD Hotfix 1 - Wii", "your REX 0\xC2\xBD Hotfix 1 (Wii) download", "rex_" },
    };
    constexpr int kCount = int(sizeof(kVersions) / sizeof(kVersions[0]));

#ifdef _WIN32
    constexpr const char* kExeName = "projectm.exe";
    constexpr const char* kGameLib = "game.dll";
#else
    constexpr const char* kExeName = "projectm";
    constexpr const char* kGameLib = "game.so";
#endif

    fs::path root;

    // Started by RecompLauncher (docs/recomplauncher.md): it brings the updates and shows errors itself.
    const bool managed = [] { const char* e = std::getenv("RECOMPLAUNCHER"); return e && std::strcmp(e, "1") == 0; }();
    bool tieGame = false; // --play from RecompLauncher: the game ends with us

    fs::path ExePath(const Version& v) { return root / "runtime" / v.buildDir / kExeName; } // ships with us
    fs::path GameLib(const Version& v) { return root / "runtime" / v.buildDir / kGameLib; } // built by SET UP

    bool HaveDisc() { return fs::exists(root / "Disc" / "DATA" / "sys" / "main.dol"); }
    bool HaveMod(const Version& v) { return !v.modDir || fs::exists(root / fs::u8path(v.data) / v.modDir / "pf"); }

    // Empty when playable, else what is missing. Set up (tools/nexus_build.py) builds the game on this PC
    // from the player's own disc image and mod download.
    std::string appVersion = "dev"; // <root>/VERSION

    // Version that built this game (runtime/<build>/nexus_version.txt, written by nexus_build.py); empty = unknown.
    std::string BuiltVersion(const Version& v)
    {
        std::ifstream f(ExePath(v).parent_path() / "nexus_version.txt");
        std::string s;
        std::getline(f, s);
        return s;
    }

    std::string Missing(const Version& v)
    {
        const bool haveLib = fs::exists(root / "assets" / (std::string(v.image) + ".elf")) && fs::exists(GameLib(v));
        const std::string built = BuiltVersion(v);
        // Updated from 0.1.17 or older (whole game in one exe): no game library yet, but it was set up before.
        if (!haveLib && !built.empty() && built != appVersion && HaveDisc() && HaveMod(v))
            return "Updated to " + appVersion + ": press UPDATE GAME to rebuild (a few minutes; downloads the compiler once).";
        if (!haveLib)
            return !HaveDisc() ? "Set up: needs your Brawl (USA) disc image." :
                   !HaveMod(v) ? std::string("Set up: needs ") + v.dataLabel + "." : "Set up: ready to build.";
        if (!built.empty() && built != appVersion) // updated launcher: rebuild with the new runtime
            return "Updated to " + appVersion + ": press UPDATE GAME to rebuild (only changed parts, a few minutes).";
        return {};
    }

    upd::Updater updater;

    // Collect logs sends pm_net.log as a copy without Steam names and full IDs (logs get attached to public
    // issues; Steam's own lines and logs from older versions have them).
    void WriteSharedNetLog()
    {
        const fs::path from = root / "logs" / "pm_net.log", to = root / "logs" / "pm_net.shared.log";
        std::error_code ec;
        fs::remove(to, ec);
        std::ifstream in(from, std::ios::binary);
        if (!in)
            return;
        std::ofstream o(to, std::ios::binary);
        std::string line;
        while (std::getline(in, line))
        {
            const std::string s = logprivacy::Scrub(line);
            if (!s.empty())
                o << s << '\n';
        }
    }

#ifndef _WIN32
    // POSIX child process: stdout+stderr to `log` (truncated), working dir `cwd`, optional lower priority.
    // Returns the pid, or -1 (errno set) when fork fails; exec errors exit the child with 127.
    pid_t Spawn(const std::vector<std::string>& args, const fs::path& cwd, const fs::path& log, bool lowPriority)
    {
        std::vector<char*> argv;
        for (const std::string& a : args)
            argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        const pid_t pid = fork();
        if (pid != 0)
            return pid;
        int fd = log.empty() ? open("/dev/null", O_WRONLY) : open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0)
            dup2(fd, 1), dup2(fd, 2), close(fd);
        int in = open("/dev/null", O_RDONLY);
        if (in >= 0)
            dup2(in, 0), close(in);
        if (lowPriority)
            setpriority(PRIO_PROCESS, 0, 10);
#ifdef __linux__
        if (tieGame)
            prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
        if (!cwd.empty() && chdir(cwd.c_str()) != 0)
            _exit(127);
        execvp(argv[0], argv.data());
        _exit(127);
    }

    // True once pid has exited (code = exit code, or 128 + signal).
    bool Reaped(pid_t& pid, int& code)
    {
        int st = 0;
        if (pid <= 0 || waitpid(pid, &st, WNOHANG) != pid)
            return false;
        code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        pid = -1;
        return true;
    }

    // xdg-open a file, folder or URL (detached; no log).
    void OpenExternal(const std::string& what)
    {
        pid_t p = Spawn({ "xdg-open", what }, {}, {}, false);
        if (p > 0)
            std::thread([p] { int st; waitpid(p, &st, 0); }).detach();
    }

    // Bug reports: logs/ + VERSION -> ~/Desktop (or ~) /ProjectNexus-logs.tar.gz, then shows the folder.
    bool CollectLogs(std::string& err)
    {
        const char* home = std::getenv("HOME");
        if (!home)
            return err = "HOME is not set.", false;
        fs::path dir = fs::path(home) / "Desktop";
        std::error_code ec;
        if (!fs::is_directory(dir, ec))
            dir = home;
        const fs::path out = dir / "ProjectNexus-logs.tar.gz";
        fs::remove(out, ec);
        WriteSharedNetLog();
        pid_t p = Spawn({ "tar", "czf", out.string(), "--ignore-failed-read", "--exclude=logs/pm_net.log", "logs", "VERSION" }, root, {}, false);
        int st = 0;
        if (p <= 0 || waitpid(p, &st, 0) != p || !fs::exists(out))
            return err = "Could not create " + out.string() + " (is tar installed?).", false;
        OpenExternal(dir.string());
        return true;
    }
#endif

#ifdef _WIN32
    // Bug reports: logs/ + VERSION -> Desktop\ProjectNexus-logs.zip (bundled 7-Zip,
    // no console window), then shows it in Explorer. Logs contain local paths (e.g. the Windows user name).
    bool CollectLogs(std::string& err)
    {
        wchar_t* desk = nullptr;
        fs::path out;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk)))
            out = fs::path(desk) / "ProjectNexus-logs.zip";
        CoTaskMemFree(desk);
        if (out.empty())
            return err = "Could not find the Desktop folder.", false;
        fs::path sz = root / "external" / "7zip" / "7z.exe";
        if (!fs::exists(sz))
            return err = "7-Zip is missing from the install (external/7zip). Zip the logs folder by hand: " + (root / "logs").string(), false;
        std::error_code ec;
        fs::remove(out, ec);
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        // Staged copy: build logs reach hundreds of MB (a 900 MB set outlasted the 30 s wait and the zip came out
        // truncated, game log missing). Files over 2 MB keep only their last 2 MB (where errors are).
        WriteSharedNetLog();
        const fs::path stage = fs::path(tmp) / "ProjectNexus-logs";
        fs::remove_all(stage, ec);
        constexpr uintmax_t kKeep = 2u << 20;
        auto stageFile = [&](const fs::path& from, const fs::path& to) {
            std::error_code e;
            const uintmax_t size = fs::file_size(from, e);
            if (e)
                return;
            fs::create_directories(to.parent_path(), e);
            std::ifstream in(from, std::ios::binary);
            std::ofstream o(to, std::ios::binary);
            if (size > kKeep)
            {
                in.seekg(std::streamoff(size - kKeep));
                o << "[... first " << (size - kKeep) << " bytes cut by Collect logs ...]\n";
            }
            o << in.rdbuf();
        };
        for (auto it = fs::recursive_directory_iterator(root / "logs", ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
            if (it->is_regular_file(ec) && it->path().filename() != "pm_net.log")
                stageFile(it->path(), stage / "logs" / fs::relative(it->path(), root / "logs", ec));
        stageFile(root / "VERSION", stage / "VERSION");
        std::wstring cmd = L"\"" + sz.wstring() + L"\" a -tzip -bso0 -bsp0 \"" + out.wstring() + L"\" \"" + (stage / "*").wstring() + L"\"";
        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, root.c_str(), &si, &pi))
            return err = "Could not start 7-Zip (error " + std::to_string(GetLastError()) + ").", false;
        WaitForSingleObject(pi.hProcess, 30000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (!fs::exists(out)) // 7-Zip exits 1 (warning) when an optional file is missing; the zip is still made
            return err = "Could not create " + out.string() + ".", false;
        std::wstring sel = L"/select,\"" + out.wstring() + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", sel.c_str(), nullptr, SW_SHOWNORMAL);
        return true;
    }
#endif

    // Updates panel: current / latest version, release notes, download progress.
    // Settings panel: volume mixer, saved to <root>/settings.ini (the game reads it when sound starts:
    // runtime hle/audio.cpp LoadMixer). Music = streamed tracks, effects = everything else.
    struct Mixer { int master = 100, music = 100, sfx = 100; } mixer;
    // Online (settings.ini, read by the game's net/session.cpp; the host's choice is used by both players).
    int netMode = 2;   // 0 lockstep (Dolphin-style), 1 rollback, 2 smooth (default)
    int netDelay = -1; // -1 auto from the ping, else 1-8 frames
    const char* const kNetModes[3] = { "lockstep", "rollback", "smooth" };
    GfxSettings gfx; // graphics keys of settings.ini (also changed by the game's F10 menu)

    void LoadMixer()
    {
        gfx = GfxSettings{};
        gfx.Load(root / "settings.ini");
        std::ifstream f(root / "settings.ini");
        std::string line;
        while (std::getline(f, line))
        {
            size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            std::string k = line.substr(0, eq);
            int v = std::clamp(std::atoi(line.c_str() + eq + 1), 0, 100);
            if (k == "net_mode")
                netMode = line.substr(eq + 1) == "rollback" ? 1 : line.substr(eq + 1) == "lockstep" ? 0 : 2;
            else if (k == "net_delay")
                netDelay = line.substr(eq + 1) == "auto" ? -1 : std::clamp(std::atoi(line.c_str() + eq + 1), 1, 8);
            else if (k == "master") mixer.master = v;
            else if (k == "music") mixer.music = v;
            else if (k == "sfx") mixer.sfx = v;
        }
    }

    void SaveMixer()
    {
        std::ofstream f(root / "settings.ini");
        f << "master=" << mixer.master << "\nmusic=" << mixer.music << "\nsfx=" << mixer.sfx << "\n";
        f << "net_mode=" << kNetModes[netMode] << "\nnet_delay=" << (netDelay < 0 ? std::string("auto") : std::to_string(netDelay)) << "\n";
        f << "gfx_backend=" << gfx.backend << "\ngfx_msaa=" << gfx.msaa << "\ngfx_aniso=" << gfx.aniso << "\ngfx_vsync=" << int(gfx.vsync)
          << "\ngfx_wide=" << gfx.wide << "\nwindow_size=" << gfx.width << "x" << gfx.height << "\n";
    }

    // Deletes one game's build output (and optionally its copied mod files); returns a status line.
    std::string RemoveGame(const Version& v, bool modFiles)
    {
        std::error_code ec;
        uintmax_t n = 0;
        auto rm = [&](const fs::path& p) { if (fs::exists(p, ec)) n += fs::remove_all(p, ec); };
        const fs::path build = GameLib(v).parent_path(); // projectm and its DLLs ship with us: only what SET UP built
        rm(GameLib(v)), rm(build / "game.pdb"), rm(build / "gameobj"), rm(build / "nexus_version.txt");
        rm(root / (std::string(v.image) == "brawl" ? "generated" : "generated_" + std::string(v.image)));
        for (const char* ext : { ".elf", ".functions.toml", ".branches.bin", ".jumptargets.bin", ".layout.bin", ".layout.json",
                                 ".splices.bin", ".toggles.bin" })
            rm(root / "assets" / (std::string(v.image) + ext));
        if (modFiles)
            rm(root / fs::u8path(std::string(v.data).substr(0, std::string(v.data).find('/'))));
        return std::string(v.name) + " removed (" + std::to_string(n) + " files)." + (ec ? " Some files were in use." : "");
    }

    // "Add to Steam" on the front of the launcher; the result shows in the status line.
    void AddToSteamButton(std::string& status, bool& statusError)
    {
        // steamsc::AddToSteam waits up to 30 s for Steam to close: run it off the UI thread.
        static std::atomic<bool> adding{ false };
        static std::mutex resultLock;
        static std::string result;
        ImGui::BeginDisabled(adding);
        if (ImGui::Button(adding ? "Adding..." : "Add to Steam"))
        {
            adding = true;
            std::thread([r = root] {
#ifdef _WIN32
                const fs::path target = r / "runtime" / "build" / "launcher.exe", icon = r / "runtime" / "res" / "icon.ico";
#else
                // The start script (sets the working dir, then runs runtime/build_linux/launcher).
                const fs::path target = r / "ProjectNexus.sh", icon = r / "runtime" / "res" / "icon.png";
#endif
                std::string msg = steamsc::AddToSteam("Project Nexus", target, icon,
                    { { r / "installer" / "art" / "background.jpg", "_hero" }, { r / "installer" / "art" / "logo.jpg", "_logo" },
                      { r / "runtime" / "res" / "launcher_bg.jpg", "" } });
                std::lock_guard<std::mutex> g(resultLock);
                result = msg;
                adding = false;
            }).detach();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Adds Project Nexus to your Steam library (Big Picture, Steam Deck-style controller setup,\nlaunching from Steam). Steam closes and reopens if it is running.");
        std::lock_guard<std::mutex> g(resultLock);
        if (!result.empty())
            status = result, statusError = false, result.clear();
    }

    std::string forceTab;
    void DrawSettings(bool& open, float scale, bool canPlay, bool& openControls, bool busy)
    {
        if (!open)
            return;
        ImGui::SetNextWindowSize(ImVec2(520 * scale, 0), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22 * scale, 18 * scale));
        const bool visible = ImGui::Begin("Settings", &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                                                ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::PopStyleVar();
        if (!visible)
            return ImGui::End();
        // Categories. The window keeps one width; its height follows the open tab.
        ImGui::Dummy(ImVec2(476 * scale, 0));
        // forceTab: a tab to open (PM_LAUNCHER_OPEN=settings:<tab>, layout tests).
        auto tab = [&](const char* name) { return ImGui::BeginTabItem(name, nullptr, forceTab == name ? ImGuiTabItemFlags_SetSelected : 0); };
        if (ImGui::BeginTabBar("##settings"))
        {
            if (tab("Display"))
            {
                ImGui::Spacing();
            {
                // The game renders at the window's resolution (fullscreen: the display's). WebGPU on D3D12 / Vulkan /
                // D3D11: the same options on AMD, NVIDIA and Intel.
                static const char* const sizes[] = { "1280x720", "1600x900", "1920x1080", "2560x1440", "3200x1800", "3840x2160" };
                static const int msaa[] = { 1, 4 }, aniso[] = { 1, 2, 4, 8, 16 }; // Dawn: MSAA 1 or 4 only
                static const char* const msaaN[] = { "Off", "4x" };
                static const char* const anisoN[] = { "Off", "2x", "4x", "8x", "16x" };
    #ifdef _WIN32
                static const char* const apis[] = { "auto", "d3d12", "vulkan", "d3d11" };
                static const char* const apiN[] = { "Automatic", "Direct3D 12", "Vulkan", "Direct3D 11" };
                constexpr int kApis = 4;
    #else
                static const char* const apis[] = { "auto", "vulkan" };
                static const char* const apiN[] = { "Automatic", "Vulkan" };
                constexpr int kApis = 2;
    #endif
                bool g = false;
                char cur[24];
                std::snprintf(cur, sizeof(cur), "%dx%d", gfx.width, gfx.height);
                ImGui::PushItemWidth(220 * scale);
                if (ImGui::BeginCombo("Window resolution", cur))
                {
                    for (const char* sz : sizes)
                        if (ImGui::Selectable(sz, std::string(sz) == cur))
                            std::sscanf(sz, "%dx%d", &gfx.width, &gfx.height), g = true;
                    ImGui::EndCombo();
                }
                static const char* const wides[] = { "fit", "wide", "stretch" };
                static const char* const wideN[] = { "16:9 with bars", "Ultrawide (more of the stage)", "Stretched" };
                int w = gfx.wide == "wide" ? 1 : gfx.wide == "stretch" ? 2 : 0;
                if (ImGui::Combo("Wide screens", &w, wideN, 3)) gfx.wide = wides[w], g = true;
                int m = 0, a = 0, b = 0;
                for (int i = 0; i < 2; i++) m = msaa[i] == gfx.msaa ? i : m;
                for (int i = 0; i < 5; i++) a = aniso[i] == gfx.aniso ? i : a;
                for (int i = 0; i < kApis; i++) b = gfx.backend == apis[i] ? i : b;
                if (ImGui::Combo("Anti-aliasing (MSAA)", &m, msaaN, 2)) gfx.msaa = msaa[m], g = true;
                if (ImGui::Combo("Anisotropic filtering", &a, anisoN, 5)) gfx.aniso = aniso[a], g = true;
                if (ImGui::Combo("Graphics API", &b, apiN, kApis)) gfx.backend = apis[b], g = true;
                g |= ImGui::Checkbox("VSync", &gfx.vsync);
                ImGui::PopItemWidth();
                if (g)
                    SaveMixer();
                ImGui::TextDisabled("In a game: F10 or L3+R3 opens the same settings.");
            }
                ImGui::EndTabItem();
            }
            if (tab("Audio"))
            {
                ImGui::Spacing();
            bool changed = false;
            ImGui::PushItemWidth(-1);
            ImGui::TextUnformatted("Master");
            changed |= ImGui::SliderInt("##master", &mixer.master, 0, 100, "%d%%");
            ImGui::TextUnformatted("Music");
            changed |= ImGui::SliderInt("##music", &mixer.music, 0, 100, "%d%%");
            ImGui::TextUnformatted("Sound effects and voices");
            changed |= ImGui::SliderInt("##sfx", &mixer.sfx, 0, 100, "%d%%");
            ImGui::PopItemWidth();
            if (changed)
                SaveMixer();
            ImGui::Spacing();
            if (ImGui::Button("Reset to 100%"))
                mixer = Mixer{}, SaveMixer();
            ImGui::Spacing();
            ImGui::TextDisabled("Applies the next time a game starts. Works in all three games and online\n(only your own speakers change).");
                ImGui::EndTabItem();
            }
            if (tab("Controls"))
            {
                ImGui::Spacing();
            ImGui::TextWrapped("Rebind buttons, sticks and triggers for players 1-4 (keyboard or any controller). "
                               "In a game, press F1 at any time. Saved for all three games.");
            ImGui::BeginDisabled(!canPlay);
            if (ImGui::Button("Open controls (starts the selected game)"))
                openControls = true, open = false;
            ImGui::EndDisabled();
            if (!canPlay)
                ImGui::TextDisabled("Set up the selected game first.");
                ImGui::EndTabItem();
            }
            if (tab("Online"))
            {
                ImGui::Spacing();
            const char* modes[] = { "Lockstep (Dolphin-style: waits, never rewinds)", "Rollback (lowest input lag)",
                                    "Smooth (recommended)" };
            ImGui::PushItemWidth(320 * scale);
            if (ImGui::Combo("Netcode", &netMode, modes, 3))
                SaveMixer();
            const char* delays[] = { "Auto (from the ping)", "1 frame", "2 frames", "3 frames", "4 frames",
                                     "5 frames", "6 frames", "7 frames", "8 frames" };
            int d = netDelay < 0 ? 0 : netDelay;
            if (ImGui::Combo("Input delay", &d, delays, 9))
                netDelay = d == 0 ? -1 : d, SaveMixer();
            ImGui::PopItemWidth();
            ImGui::TextWrapped("For Steam rooms and for Netplay (join code). When you host, these apply to every player. "
                               "In a match: F2 shows ping and sync.");
                ImGui::EndTabItem();
            }
            if (tab("Games"))
            {
                ImGui::Spacing();
            ImGui::TextWrapped("Deletes a game's build from this PC (about 1-2 GB). Your saves and settings stay; SET UP builds it again.");
            static bool withFiles = false;
            static std::string removed;
            for (int i = 0; i < kCount; i++)
            {
                const Version& v = kVersions[i];
                const bool built = fs::exists(GameLib(v)) || fs::exists(root / "assets" / (std::string(v.image) + ".elf"));
                ImGui::PushID(i);
                ImGui::BeginDisabled(!built || busy);
                if (ImGui::Button("Remove"))
                    ImGui::OpenPopup("confirm");
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::Text("%s%s", v.name, built ? "" : "  (not set up)");
                if (ImGui::BeginPopupModal("confirm", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
                {
                    ImGui::Text("Remove %s?", v.name);
                    if (v.modDir)
                        ImGui::Checkbox("Also delete the copied mod files (you will need the download again)", &withFiles);
                    if (ImGui::Button("Remove", ImVec2(120 * scale, 0)))
                    {
                        removed = RemoveGame(v, withFiles && v.modDir);
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel", ImVec2(120 * scale, 0)))
                        ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
            if (!removed.empty())
                ImGui::TextDisabled("%s", removed.c_str());
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        forceTab.clear();
        ImGui::End();
    }

    void DrawUpdates(bool& open, float scale, bool busy, bool& quitForUpdate, std::string& status, bool& statusError)
    {
        if (!open)
            return;
        ImGui::SetNextWindowSize(ImVec2(520 * scale, 320 * scale), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20 * scale, 16 * scale));
        const bool visible = ImGui::Begin("Updates", &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleVar();
        if (!visible)
            return ImGui::End();
        using U = upd::Updater;
        const int st = updater.state;
        std::string latest, notes, error;
        {
            std::lock_guard<std::mutex> l(updater.m);
            latest = updater.latest, notes = updater.notes, error = updater.error;
        }
        ImGui::Text("Installed: %s", appVersion.c_str());
        if (st == U::Checking)
            ImGui::TextUnformatted("Checking for updates...");
        else if (st == U::UpToDate)
            ImGui::TextUnformatted("You have the latest version.");
        else if (st == U::Failed)
            ImGui::TextWrapped("%s", error.c_str());
        else if (st >= U::Available)
            ImGui::Text("New version: %s", latest.c_str());
        ImGui::Separator();
        if (!notes.empty() && st >= U::Available)
        {
            ImGui::BeginChild("notes", ImVec2(0, -60 * scale), true);
            ImGui::TextWrapped("%s", notes.c_str());
            ImGui::EndChild();
        }
        else
            ImGui::Dummy(ImVec2(0, std::max(0.f, ImGui::GetContentRegionAvail().y - 60 * scale)));
        if (st == U::Downloading)
        {
            float f = updater.total > 0 ? float(updater.got) / float(updater.total) : 0.f;
            char label[64];
            std::snprintf(label, sizeof(label), "%.0f / %.0f MB", updater.got / 1048576.0, updater.total / 1048576.0);
            ImGui::ProgressBar(f, ImVec2(-1, 0), label);
        }
        else if (st == U::Available)
        {
            ImGui::BeginDisabled(busy);
#ifdef _WIN32
            if (ImGui::Button("Download and install", ImVec2(-1, 40 * scale)))
#else
            if (ImGui::Button("Open the download page", ImVec2(-1, 40 * scale)))
#endif
                updater.Download();
            ImGui::EndDisabled();
            if (busy)
                ImGui::TextDisabled("Wait for the game or the set up to finish first.");
        }
        else if (st == U::Ready)
        {
            std::string err;
            if (updater.RunInstaller(root, err))
                quitForUpdate = true; // the installer replaces our files, then starts the new launcher
            else
                status = err, statusError = true, open = false;
        }
        else if (ImGui::Button("Check for updates", ImVec2(-1, 40 * scale)))
            updater.Check();
        ImGui::End();
    }

    void SetEnv(const char* name, const char* value);

    // ---- Set up: file pickers + the build process (one at a time) ----
    struct Setup
    {
        int index = -1;          // version being set up
        int step = 0;            // 0 idle, 1 disc dialog open, 2 mod dialog open, 3 building, 4 asking: file or folder
        std::string wbfs, mod;
        SDL_Mutex* lock = nullptr;
        std::string picked;      // dialog result (the callback may run on another thread)
        bool pickDone = false;
        std::string progress;    // last "## " line of the build log
        std::string error;       // last "ERROR: " line
        fs::path log;
#ifdef _WIN32
        HANDLE proc = nullptr;
#else
        pid_t proc = -1;
#endif
        double nextPoll = 0;
        int pct = 0;             // overall percent ("%% n" lines)
        double startTime = 0;    // seconds (SDL_GetTicks) when the build started
        double compileStart = 0; // when pct first reached the compile phase (27), for the time estimate
    } setup;

    double Now() { return SDL_GetTicks() / 1000.0; }

    std::string Minutes(double s)
    {
        int m = int(s / 60 + 0.5);
        return m < 1 ? "under a minute" : m == 1 ? "about 1 minute" : "about " + std::to_string(m) + " minutes";
    }

    // "12:34 elapsed - about 9 minutes left" (estimate from the compile rate, the long part).
    std::string BuildTimes()
    {
        double t = Now() - setup.startTime;
        char el[32];
        std::snprintf(el, sizeof(el), "%d:%02d elapsed", int(t) / 60, int(t) % 60);
        std::string s = el;
        if (setup.compileStart > 0 && setup.pct >= 31)
        {
            double rate = (Now() - setup.compileStart) / (setup.pct - 27);
            s += "  \xC2\xB7  " + Minutes(rate * (100 - setup.pct)) + " left";
        }
        else if (setup.pct < 100)
            s += "  \xC2\xB7  estimating time left...";
        return s;
    }

    void SDLCALL OnPicked(void*, const char* const* files, int)
    {
        SDL_LockMutex(setup.lock);
        setup.picked = files && files[0] ? files[0] : "";
        setup.pickDone = true;
        SDL_UnlockMutex(setup.lock);
    }

    void OpenDialog(SDL_Window* w, const SDL_DialogFileFilter* filters, int n, const std::string& title)
    {
        SDL_PropertiesID p = SDL_CreateProperties();
        SDL_SetPointerProperty(p, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, w);
        SDL_SetPointerProperty(p, SDL_PROP_FILE_DIALOG_FILTERS_POINTER, (void*)filters);
        SDL_SetNumberProperty(p, SDL_PROP_FILE_DIALOG_NFILTERS_NUMBER, n);
        SDL_SetStringProperty(p, SDL_PROP_FILE_DIALOG_TITLE_STRING, title.c_str());
        SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_OPENFILE, OnPicked, nullptr, p);
        SDL_DestroyProperties(p);
    }

    void PickDisc(SDL_Window* w)
    {
        static const SDL_DialogFileFilter filters[] = { { "Wii disc image (.wbfs, .iso)", "wbfs;iso;rvz;gcz" }, { "All files", "*" } };
        setup.step = 1;
        OpenDialog(w, filters, 2, "Pick your Super Smash Bros. Brawl (USA) disc image");
    }

    // The mod's download as it comes (.zip/.rar/.7z).
    void PickModFile(SDL_Window* w)
    {
        static const SDL_DialogFileFilter filters[] = { { "Mod download (.zip, .rar, .7z)", "zip;rar;7z" },
                                                        { "All files", "*" } };
        setup.step = 2;
        OpenDialog(w, filters, 2, std::string("Pick ") + kVersions[setup.index].dataLabel + " (.zip, .rar or .7z)");
    }

    // An already extracted copy (the build script finds <mod>/pf anywhere under it).
    void PickModFolder(SDL_Window* w)
    {
        setup.step = 2;
        SDL_PropertiesID p = SDL_CreateProperties();
        SDL_SetPointerProperty(p, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, w);
        SDL_SetStringProperty(p, SDL_PROP_FILE_DIALOG_TITLE_STRING,
                              (std::string("Pick the folder you extracted ") + kVersions[setup.index].dataLabel + " to").c_str());
        SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_OPENFOLDER, OnPicked, nullptr, p);
        SDL_DestroyProperties(p);
    }

    // Step 4: ask whether the mod is still a download file or already extracted.
    void DrawModChoice(SDL_Window* w, float scale, ImFont* title)
    {
        if (setup.step != 4)
            return;
        const Version& v = kVersions[setup.index];
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(560 * scale, 0), ImGuiCond_Always);
        ImGui::SetNextWindowFocus();
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.07f, 0.08f, 0.11f, 1));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1, 1, 1, 0.14f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14 * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * scale, 24 * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10 * scale);
        ImGui::Begin("##modchoice", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::PushFont(title);
        ImGui::Text("Where is %s?", v.name);
        ImGui::PopFont();
        ImGui::Spacing();
        ImGui::TextWrapped("Pick %s the way you have it. Your files stay on this PC; nothing is uploaded.", v.dataLabel);
        ImGui::Spacing();
        const ImVec2 bs(ImGui::GetContentRegionAvail().x, 46 * scale);
        if (ImGui::Button("Download file  (.zip / .rar / .7z)", bs))
            PickModFile(w);
        if (ImGui::Button("Extracted folder", bs))
            PickModFolder(w);
        ImGui::Spacing();
        if (ImGui::Button("Cancel", ImVec2(120 * scale, 34 * scale)))
            setup.step = 0;
        ImGui::End();
        ImGui::PopStyleVar(4);
        ImGui::PopStyleColor(2);
    }

    bool StartBuild(std::string& err)
    {
        const Version& v = kVersions[setup.index];
        fs::create_directories(root / "logs");
        setup.log = root / "logs" / ("setup_" + std::string(v.id) + ".log");
        setup.error.clear();
#ifdef _WIN32
        fs::path py = root / "python" / "python.exe"; // the install's embedded Python; dev box: PATH
        std::wstring cmd = fs::exists(py) ? L"\"" + py.wstring() + L"\"" : L"python";
        cmd += L" -I -u \"" + (root / "tools" / "nexus_build.py").wstring() + L"\" --game " + fs::u8path(v.id).wstring();
        if (!setup.wbfs.empty())
            cmd += L" --wbfs \"" + fs::u8path(setup.wbfs).wstring() + L"\"";
        if (!setup.mod.empty())
            cmd += L" --mod \"" + fs::u8path(setup.mod).wstring() + L"\"";
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        HANDLE out = CreateFileW(setup.log.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                                 nullptr, root.c_str(), &si, &pi);
        if (out != INVALID_HANDLE_VALUE)
            CloseHandle(out);
        if (!ok)
        {
            err = "Could not start the build (error " + std::to_string(GetLastError()) + ").";
            return false;
        }
        CloseHandle(pi.hThread);
        setup.proc = pi.hProcess;
#else
        std::vector<std::string> args = { "python3", "-I", "-u", (root / "tools" / "nexus_build.py").string(), "--game", v.id };
        if (!setup.wbfs.empty())
            args.insert(args.end(), { "--wbfs", setup.wbfs });
        if (!setup.mod.empty())
            args.insert(args.end(), { "--mod", setup.mod });
        setup.proc = Spawn(args, root, setup.log, true);
        if (setup.proc <= 0)
        {
            err = std::string("Could not start the build: ") + std::strerror(errno) + ".";
            return false;
        }
#endif
        setup.step = 3;
        setup.progress = "Starting...";
        setup.pct = 0;
        setup.startTime = Now();
        setup.compileStart = 0;
        return true;
    }

    // Updates progress / error from the log; true once the build process has exited (code = exit code).
    bool PollBuild(int& code)
    {
        std::ifstream f(setup.log);
        std::string line;
        while (std::getline(f, line))
        {
            if (line.rfind("## ", 0) == 0)
                setup.progress = line.substr(3);
            else if (line.rfind("%% ", 0) == 0)
            {
                setup.pct = std::atoi(line.c_str() + 3);
                if (setup.pct >= 27 && setup.compileStart == 0)
                    setup.compileStart = Now();
            }
            else if (line.rfind("ERROR: ", 0) == 0)
                setup.error = line.substr(7);
        }
#ifdef _WIN32
        if (WaitForSingleObject(setup.proc, 0) != WAIT_OBJECT_0)
            return false;
        DWORD c = 0;
        GetExitCodeProcess(setup.proc, &c);
        CloseHandle(setup.proc);
        setup.proc = nullptr;
        code = int(c);
#else
        if (!Reaped(setup.proc, code))
            return false;
        if (code == 127 && setup.error.empty())
            setup.error = "python3 is not installed (sudo apt-get install python3).";
#endif
        return true;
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
        }
    }

    void SaveSettings()
    {
        std::ofstream f(root / "launcher.ini");
        f << "version=" << kVersions[settings.selected].id << "\nfullscreen=" << settings.fullscreen << "\n";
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
    pid_t gamePid = -1;
    void* gameProcess = nullptr; // non-null while the game runs (the UI tests it like the Windows HANDLE)
#endif
    int runningIndex = -1;

    bool Launch(int index, std::string& err)
    {
        const Version& v = kVersions[index];
        fs::create_directories(root / "logs");
        fs::path log = root / "logs" / (std::string(v.id) + ".log");
        std::error_code ec; // keep the last run's log (e.g. a crash) as <id>.prev.log
        if (fs::exists(log))
            fs::rename(log, root / "logs" / (std::string(v.id) + ".prev.log"), ec);
        fs::path exe = ExePath(v);
        SetEnv("PM_WATCHDOG", "0"); // the runtime's default is a 15 s debug timer
        const char* mode = managed ? std::getenv("RECOMPLAUNCHER_MODE") : nullptr;
        SetEnv("PM_FULLSCREEN", settings.fullscreen || (mode && std::strcmp(mode, "bigpicture") == 0) ? "1" : nullptr);
        SetEnv("PM_NO_AUDIO", nullptr); // sound always on
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD); // release the GameCube adapter for the game (re-opened on exit)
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
            SDL_InitSubSystem(SDL_INIT_GAMEPAD);
            return false;
        }
        if (tieGame)
            if (HANDLE job = CreateJobObjectW(nullptr, nullptr)) // never closed: Windows ends the game when we end
            {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
                li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
                AssignProcessToJobObject(job, pi.hProcess);
            }
        CloseHandle(pi.hThread);
        gameProcess = pi.hProcess;
#else
        gamePid = Spawn({ exe.string() }, exe.parent_path(), log, false);
        if (gamePid <= 0)
        {
            err = "Could not start " + exe.string() + ": " + std::strerror(errno) + ".";
            SDL_InitSubSystem(SDL_INIT_GAMEPAD);
            return false;
        }
        gameProcess = &gamePid;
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
        if (!Reaped(gamePid, code))
            return false;
#endif
        gameProcess = nullptr;
        return true;
    }


    // Online panel (docs/design_online.md): the same Steam lobbies as the game's in-game Online menu (shared
    // client net/lobby_client.h; Steam runs in pm_net.exe). Here it works for every version (the in-game Wi-Fi
    // hook is vanilla only so far); on GO the game starts with PM_NET=host|join and shows the armed badge.
    // Second way, without Steam: direct play (join code or address; netrelay/direct.inl), same client and same GO.
    net::LobbyClient online;
    int onlineFor = -1; // version the lobby is for (tag computed for it)

    void DrawOnline(bool& open, float scale)
    {
        if (!open)
            return;
        ImGui::SetNextWindowSize(ImVec2(600 * scale, 600 * scale), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::Begin("Online", &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings))
            return ImGui::End();
        using S = net::LobbyClient;
        if (onlineFor != settings.selected && online.state == S::Off)
        {
            onlineFor = settings.selected;
            online.tag = S::MakeTag(kVersions[onlineFor].id, ExePath(kVersions[onlineFor]));
        }
        // Where the in-game entry is; picks run on one shared character select in every game (host P1, joiner P2).
        static const char* kOnlineHow[] = {
            "Also in the game: main menu > Nintendo Wi-Fi Connection.",
            "Also in the game: main menu > Play Online.",
            "",
        };
        ImGui::TextWrapped("Game: %s. Both players need the same build. %s After GO, both of you pick on one character "
                           "select (host is P1, joiner is P2).", kVersions[onlineFor].name, kOnlineHow[onlineFor]);
        ImGui::Separator();
        if (online.state == S::Off)
        {
            ImGui::SeparatorText("Steam rooms");
            ImGui::TextWrapped("Public rooms, private rooms with a code, Steam invites, spectators. The Steam client must be running.");
            if (ImGui::Button("Connect to Steam"))
                online.Start(root / "runtime" / PM_BUILD_DIR / net::kPmNetName, root / "logs" / "pm_net.log");
            ImGui::SeparatorText("Direct play (no Steam)");
            ImGui::TextWrapped("One player hosts and gets a join code, the others type it in. Also works with an address on your own network or a VPN. 2 to 4 players.");
            if (ImGui::Button("Direct play"))
                online.Start(root / "runtime" / PM_BUILD_DIR / net::kPmNetName, root / "logs" / "pm_net.log", true);
        }
        else if (online.state == S::Starting)
            ImGui::TextUnformatted(online.direct ? "Starting..." : "Starting Steam...");
        else
        {
            if (online.direct)
                ImGui::TextUnformatted("Direct play (no Steam)");
            else
                ImGui::Text("Signed in as %s", online.me.c_str());
            if (online.state == S::Ready && !online.directJoining)
            {
                ImGui::SameLine();
                if (ImGui::SmallButton(online.direct ? "Use Steam rooms instead" : "Use direct play instead"))
                {
                    const bool toDirect = !online.direct;
                    online.Stop();
                    online.Start(root / "runtime" / PM_BUILD_DIR / net::kPmNetName, root / "logs" / "pm_net.log", toDirect);
                }
            }
            if (online.state == S::Ready)
                ImGui::TextDisabled("Netcode and input delay: Settings > Online.");
            net::DrawRooms(online, scale);
        }
        if (!online.message.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, online.messageError ? ImVec4(1, 0.55f, 0.48f, 1) : ImVec4(0.7f, 0.74f, 0.82f, 1));
            ImGui::TextWrapped("%s", online.message.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::End();
    }

    // ---- Look --------------------------------------------------------------------------------
    // Accent per version (card bar, glow, Play button).
    const ImVec4 kAccent[] = {
        ImVec4(0.93f, 0.27f, 0.22f, 1), // Brawl: red
        ImVec4(0.20f, 0.82f, 0.50f, 1), // Project+: green
        ImVec4(0.90f, 0.20f, 0.45f, 1), // REX: magenta
    };

    ImU32 Col(const ImVec4& c, float a = 1) { return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, c.w * a)); }
    ImVec4 Mix(const ImVec4& a, const ImVec4& b, float t) { return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t); }
    float Approach(float v, float target, float dt, float speed = 12) { return v + (target - v) * (1 - SDL_expf(-speed * dt)); }

    // Background art (runtime/res/launcher_bg.jpg, the user's own image; not in git). Pre-scaled
    // once to the window height so the GPU never minifies it (no mipmaps in SDL_Renderer).
    struct Art
    {
        SDL_Texture* tex = nullptr;
        float aspect = 0.667f; // w / h
    } art;

    void LoadArt(SDL_Renderer* r, int targetH)
    {
        fs::path path;
        for (fs::path p : { root / "runtime" / "res" / "launcher_bg.jpg", fs::u8path(SDL_GetBasePath() ? SDL_GetBasePath() : ".") / "launcher_bg.jpg" })
            if (fs::exists(p))
                path = p;
        if (path.empty())
            return;
        int w, h, n;
        unsigned char* px = stbi_load(path.string().c_str(), &w, &h, &n, 4);
        if (!px)
            return;
        art.aspect = float(w) / float(h);
        int th = std::min(h, std::max(targetH, 256)), tw = int(float(th) * art.aspect + 0.5f);
        std::vector<unsigned char> scaled(size_t(tw) * th * 4);
        stbir_resize_uint8(px, w, h, 0, scaled.data(), tw, th, 0, 4);
        stbi_image_free(px);
        if (SDL_Surface* s = SDL_CreateSurfaceFrom(tw, th, SDL_PIXELFORMAT_RGBA32, scaled.data(), tw * 4))
        {
            art.tex = SDL_CreateTextureFromSurface(r, s);
            SDL_DestroySurface(s);
            if (art.tex)
                SDL_SetTextureScaleMode(art.tex, SDL_SCALEMODE_LINEAR);
        }
    }

    struct Fonts
    {
        ImFont* body;
        ImFont* small;
        ImFont* bold;
        ImFont* title;
        ImFont* button;
    } fonts;

    ImFont* LoadFont(const char* file, float px)
    {
        ImGuiIO& io = ImGui::GetIO();
#ifdef _WIN32
        std::string path = std::string("C:/Windows/Fonts/") + file;
        if (fs::exists(path))
            return io.Fonts->AddFontFromFileTTF(path.c_str(), px);
#else
        // Segoe UI weights -> common Linux sans fonts (Noto, DejaVu, Liberation), first one present wins.
        const bool heavy = std::string(file) != "segoeui.ttf";
        static const char* const regular[] = { "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
            "/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf" };
        static const char* const bold[] = { "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
            "/usr/share/fonts/noto/NotoSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf" };
        for (const char* p : heavy ? bold : regular)
            if (fs::exists(p))
                return io.Fonts->AddFontFromFileTTF(p, px);
#endif
        ImFontConfig cfg;
        cfg.SizePixels = px;
        return io.Fonts->AddFontDefault(&cfg);
    }

    void ApplyStyle(float scale)
    {
        ImGui::StyleColorsDark();
        ImGuiStyle& s = ImGui::GetStyle();
        s.WindowPadding = ImVec2(0, 0);
        s.FramePadding = ImVec2(8, 6);
        s.ItemSpacing = ImVec2(10, 10);
        s.FrameRounding = s.GrabRounding = 5;
        s.WindowBorderSize = 0;
        ImVec4* c = s.Colors;
        c[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.08f, 0.11f, 0.98f); // panels (Online, Updates); the main window draws no background
        c[ImGuiCol_FrameBg] = ImVec4(1, 1, 1, 0.08f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(1, 1, 1, 0.14f);
        c[ImGuiCol_FrameBgActive] = ImVec4(1, 1, 1, 0.20f);
        c[ImGuiCol_CheckMark] = ImVec4(1, 1, 1, 1);
        c[ImGuiCol_NavHighlight] = ImVec4(1, 1, 1, 0.6f);
        s.ScaleAllSizes(scale);
    }

    void TextShadow(ImDrawList* dl, ImFont* f, ImVec2 p, ImU32 col, const char* t, float off)
    {
        dl->AddText(f, f->FontSize, ImVec2(p.x + off, p.y + off), IM_COL32(0, 0, 0, 160), t);
        dl->AddText(f, f->FontSize, p, col, t);
    }

    // Soft glow: stacked translucent rounded rects.
    void Glow(ImDrawList* dl, ImVec2 a, ImVec2 b, ImVec4 c, float strength, float radius, float scale)
    {
        for (int i = 1; i <= 6; i++)
        {
            float g = float(i) * 2.5f * scale;
            dl->AddRect(ImVec2(a.x - g, a.y - g), ImVec2(b.x + g, b.y + g), Col(c, strength * 0.22f / float(i)), radius + g, 0, 2.5f * scale);
        }
    }

    const char* kStatusLabel[] = { "READY", "NOT SET UP", "SETTING UP" };
}

// --prepare [--wbfs=<image>] [--pplus=<download>] [--rex=<download>]: RecompLauncher's setup step, no window. Runs
// tools/nexus_build.py on our own stdout ("progress 0.4 Text" lines) and returns its exit code.
static int Prepare(int argc, char** argv)
{
    root = FindRoot();
#ifdef _WIN32
    const fs::path py = root / "python" / "python.exe"; // the install's embedded Python; dev box: PATH
    std::wstring cmd = fs::exists(py) ? L"\"" + py.wstring() + L"\"" : L"python";
    cmd += L" -I -u \"" + (root / "tools" / "nexus_build.py").wstring() + L"\"";
    for (int i = 1; i < argc; i++)
    {
        std::wstring a = fs::u8path(argv[i]).wstring(); // argv is UTF-8 (res/utf8.manifest)
        for (size_t n = a.size(); n && a[n - 1] == L'\\'; n--)
            a += L'\\'; // a backslash before the closing quote is doubled
        cmd += L" \"" + a + L"\"";
    }
    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    for (HANDLE h : { si.hStdOutput, si.hStdError })
        SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                        root.c_str(), &si, &pi))
        return 1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    return int(code);
#else
    const std::string script = (root / "tools" / "nexus_build.py").string();
    std::vector<char*> args = { (char*)"python3", (char*)"-I", (char*)"-u", (char*)script.c_str() };
    args.insert(args.end(), argv + 1, argv + argc);
    args.push_back(nullptr);
    if (chdir(root.c_str()) == 0)
        execvp(args[0], args.data());
    std::puts("ERROR: python3 is not installed. Install it with your package manager, then set the game up again.");
    return 1;
#endif
}

// --play <id> from RecompLauncher: no window of ours. 2 = not set up, 1 = could not start, else the game's exit code.
static int PlayManaged(int index)
{
    tieGame = true;
    std::string err = Missing(kVersions[index]);
    if (!err.empty())
        return std::fprintf(stderr, "%s: %s\n", kVersions[index].name, err.c_str()), 2;
    if (!Launch(index, err))
        return std::fprintf(stderr, "%s\n", err.c_str()), 1;
    int code = 0;
    while (!GameExited(code))
        SDL_Delay(100);
    return code;
}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++)
        if (std::strcmp(argv[i], "--prepare") == 0)
            return Prepare(argc, argv);
    // --play <id>: start that version straight away (desktop shortcuts); the launcher shows
    // only if it fails or the game crashes.
    int playIndex = -1;
    for (int i = 1; i + 1 < argc; i++)
        if (std::string(argv[i]) == "--play")
            for (int v = 0; v < kCount; v++)
                if (std::string(argv[i + 1]) == kVersions[v].id)
                    playIndex = v;
    // GameCube adapter (WUP-028 on WinUSB) drives the launcher too. Only one program can hold it, so Launch()
    // shuts the gamepad subsystem down before starting the game and the main loop brings it back on exit.
    SetGcAdapterHints();
    const bool playOnly = managed && playIndex >= 0;
    if (!playOnly && !SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
        return 1;
    root = FindRoot();
    LoadSettings();
    setup.lock = SDL_CreateMutex();
    {
        std::ifstream vf(root / "VERSION");
        std::getline(vf, appVersion);
        while (!appVersion.empty() && isspace((unsigned char)appVersion.back()))
            appVersion.pop_back();
        if (appVersion.empty())
            appVersion = "dev";
        // --status: what each game's card says (install tests; no window).
        if (argc > 1 && std::string(argv[1]) == "--status")
        {
            std::ofstream out(root / "logs" / "status.txt");
            for (const Version& v : kVersions)
                out << v.id << ": " << (Missing(v).empty() ? "READY" : Missing(v)) << std::endl;
            return 0;
        }
        if (playOnly)
            return PlayManaged(playIndex);
        updater.current = appVersion;
        if (appVersion != "dev" && !managed)
            updater.Check(); // quiet check at start; the Updates button turns green when one exists
    }

    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (scale <= 0)
        scale = 1;
    SDL_Window* window = SDL_CreateWindow("Project Nexus", int(1180 * scale), int(720 * scale), SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
    if (!renderer)
        return 1;
    SDL_SetWindowMinimumSize(window, int(900 * scale), int(600 * scale));
    SDL_SetRenderVSync(renderer, 1);
    if (SDL_Surface* icon = SDL_CreateSurfaceFrom(int(kIconWidth), int(kIconHeight), SDL_PIXELFORMAT_RGBA32,
            const_cast<uint8_t*>(kIconRGBA), int(kIconWidth * 4)))
    {
        SDL_SetWindowIcon(window, icon);
        SDL_DestroySurface(icon);
    }
    int pxW, pxH;
    SDL_GetWindowSizeInPixels(window, &pxW, &pxH);
    LoadArt(renderer, pxH);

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
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ApplyStyle(scale);
    fonts.body = LoadFont("segoeui.ttf", 17 * scale);
    fonts.small = LoadFont("seguisb.ttf", 12.5f * scale);
    fonts.bold = LoadFont("seguisb.ttf", 23 * scale);
    fonts.title = LoadFont("seguibl.ttf", 44 * scale);
    fonts.button = LoadFont("seguibl.ttf", 22 * scale);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    // ImGui never reads the pad itself: its gamepad map goes by button position, so a GameCube B (west) became
    // "hold for window list" and opened an "(Untitled)" window switcher. The loop below feeds panels arrow/space keys.
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);
    ImGui_ImplSDLRenderer3_Init(renderer);

    float hoverT[kCount] = {}, selectT[kCount] = {};
    float fadeIn = 0, playHover = 0;
    ImVec4 accent = kAccent[settings.selected];
    bool running = true;
    bool onlineOpen = false;
    bool updatesOpen = false, quitForUpdate = false, settingsOpen = false;
    bool quitAfterGame = false;
    // Controller: the main screen reads pad buttons itself (up/down game, A play, X settings, Y online, Back updates,
    // B closes a panel); inside panels D-pad/stick and A become arrow keys and Space for ImGui keyboard navigation.
    std::vector<int> padButtons;
    int stickY = 0, stickX = 0;
    bool padConnected = false;
    LoadMixer();
    // Layout tests: PM_LAUNCHER_OPEN=settings[:<tab>] | online opens that panel at the start.
    if (const char* e = std::getenv("PM_LAUNCHER_OPEN"))
    {
        const std::string o = e;
        settingsOpen = o.compare(0, 8, "settings") == 0;
        onlineOpen = o == "online";
        if (o.size() > 9)
            forceTab = o.substr(9);
    }
    while (running)
    {
        const bool panelOpen = settingsOpen || onlineOpen || updatesOpen || setup.step == 4;
        if (gameProcess)
        {
            int code = 0;
            if (!GameExited(code))
            {
                SDL_Delay(100);
                SDL_Event e;
                while (SDL_PollEvent(&e)) // keep the (hidden) window responsive
                    if (e.type == SDL_EVENT_QUIT)
                        quitAfterGame = true; // SIGTERM/SIGINT/logout: the game gets it too; leave once it is gone
                continue;
            }
            if (quitAfterGame)
                break;
            const Version& v = kVersions[runningIndex];
            if (code == 0)
                status.clear(), statusError = false;
            else
            {
                status = std::string(v.name) + " stopped with code " + std::to_string(code) + ". Log: logs/" + v.id + ".log";
                statusError = true;
            }
            fadeIn = 0;
            SetGcAdapterHints(); // it may have been plugged in or out meanwhile
            SDL_InitSubSystem(SDL_INIT_GAMEPAD); // take the GameCube adapter back (released in Launch)
            SDL_ShowWindow(window);
            SDL_RaiseWindow(window);
        }

        // Set up: dialog results, then the build's progress.
        bool pickDone = false;
        std::string picked;
        SDL_LockMutex(setup.lock);
        std::swap(pickDone, setup.pickDone);
        picked = setup.picked;
        SDL_UnlockMutex(setup.lock);
        if (pickDone)
        {
            std::string err;
            if (picked.empty())
                setup.step = 0; // cancelled
            else if (setup.step == 1 && (setup.wbfs = picked, !HaveMod(kVersions[setup.index])))
                setup.step = 4; // ask: download file or extracted folder
            else
            {
                if (setup.step == 2)
                    setup.mod = picked;
                if (!StartBuild(err))
                    setup.step = 0, status = err, statusError = true;
                else
                    status = "Building on this PC. You can minimize this window; closing it does not stop the build.", statusError = false;
            }
        }
        if (setup.step == 3 && SDL_GetTicks() / 1000.0 >= setup.nextPoll)
        {
            setup.nextPoll = SDL_GetTicks() / 1000.0 + 0.5;
            int code = 0;
            if (PollBuild(code))
            {
                const Version& v = kVersions[setup.index];
                setup.step = 0;
                if (code == 0 && Missing(v).empty())
                    status = std::string(v.name) + " is ready. Press PLAY.", statusError = false;
                else
                    status = "Set up failed: " + (setup.error.empty() ? "exit code " + std::to_string(code) : setup.error) +
                             "  (log: logs/setup_" + v.id + ".log)", statusError = true;
            }
        }

        SDL_Event e;
        while (SDL_PollEvent(&e))
        {
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_GAMEPAD_ADDED)
                SDL_OpenGamepad(e.gdevice.which), padConnected = true;
            else if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
            {
                // Face buttons by their printed label, so a GameCube pad's A/B/X/Y mean the same as an Xbox pad's
                // (SDL reports position: GC B is the west button, X the east one).
                int b = e.gbutton.button;
                switch (SDL_GetGamepadButtonLabel(SDL_GetGamepadFromID(e.gbutton.which), SDL_GamepadButton(b)))
                {
                case SDL_GAMEPAD_BUTTON_LABEL_A: b = SDL_GAMEPAD_BUTTON_SOUTH; break;
                case SDL_GAMEPAD_BUTTON_LABEL_B: b = SDL_GAMEPAD_BUTTON_EAST; break;
                case SDL_GAMEPAD_BUTTON_LABEL_X: b = SDL_GAMEPAD_BUTTON_WEST; break;
                case SDL_GAMEPAD_BUTTON_LABEL_Y: b = SDL_GAMEPAD_BUTTON_NORTH; break;
                default: break;
                }
                padButtons.push_back(b);
            }
            else if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
                     (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX))
            {
                const bool vert = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY;
                int& last = vert ? stickY : stickX;
                const int v = e.gaxis.value, dir = v < -16000 ? -1 : v > 16000 ? 1 : std::abs(v) < 8000 ? 0 : last;
                if (dir != last && dir != 0)
                    padButtons.push_back(vert ? (dir < 0 ? SDL_GAMEPAD_BUTTON_DPAD_UP : SDL_GAMEPAD_BUTTON_DPAD_DOWN)
                                              : (dir < 0 ? SDL_GAMEPAD_BUTTON_DPAD_LEFT : SDL_GAMEPAD_BUTTON_DPAD_RIGHT));
                last = dir;
            }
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
        const float dt = std::min(io.DeltaTime, 0.05f);
        const float time = float(ImGui::GetTime());
        fadeIn = Approach(fadeIn, 1, dt, 6);
        accent = Mix(accent, kAccent[settings.selected], 1 - SDL_expf(-8 * dt));

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fadeIn);
        // NoBringToFrontOnFocus: clicking the backdrop must not cover an open panel (Settings/Online/Updates).
        ImGui::Begin("##launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImDrawList* bg = ImGui::GetBackgroundDrawList();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float W = io.DisplaySize.x, H = io.DisplaySize.y;

        // Backdrop: the art scaled to cover the window, dark and tinted with the accent; the full
        // poster on the left, fading into the panel.
        bg->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(8, 9, 14, 255));
        float posterW = 0;
        if (art.tex)
        {
            ImTextureID id = (ImTextureID)(intptr_t)art.tex;
            float coverH = W / art.aspect; // cover: full width, crop height (keep the logo band, ~38% down)
            float y0 = -(coverH - H) * 0.38f;
            float drift = SDL_sinf(time * 0.12f) * 10 * scale; // slow parallax drift
            bg->AddImage(id, ImVec2(-12 * scale + drift, y0 - 12 * scale), ImVec2(W + 12 * scale + drift, y0 + coverH + 12 * scale), ImVec2(0, 0), ImVec2(1, 1), IM_COL32(44, 46, 60, 255));
            bg->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W, H), Col(accent, 0.10f), Col(accent, 0.05f), IM_COL32(4, 5, 9, 200), IM_COL32(4, 5, 9, 200));
            posterW = H * art.aspect;
            bg->AddImage(id, ImVec2(0, 0), ImVec2(posterW, H));
            float fade = 140 * scale;
            bg->AddRectFilledMultiColor(ImVec2(posterW - fade, 0), ImVec2(posterW + 2, H), IM_COL32(8, 9, 14, 0), IM_COL32(8, 9, 14, 235), IM_COL32(8, 9, 14, 235), IM_COL32(8, 9, 14, 0));
            bg->AddRectFilled(ImVec2(posterW + 1, 0), ImVec2(W, H), IM_COL32(8, 9, 14, 175));
        }
        // Accent light line along the top of the panel.
        bg->AddRectFilledMultiColor(ImVec2(posterW, 0), ImVec2(W, 3 * scale), Col(accent, 0), Col(accent, 0.9f), Col(accent, 0.9f), Col(accent, 0));

        // Right panel layout.
        const float px0 = posterW + 44 * scale, px1 = W - 44 * scale, pw = px1 - px0;
        float y = 40 * scale;
        TextShadow(dl, fonts.title, ImVec2(px0, y), IM_COL32(255, 255, 255, 255), "PROJECT NEXUS", 2 * scale);
        y += fonts.title->FontSize + 2 * scale;
        dl->AddText(fonts.body, fonts.body->FontSize, ImVec2(px0 + 2 * scale, y), IM_COL32(175, 182, 200, 255), "Brawl, natively recompiled. Choose your game.");
        y += fonts.body->FontSize + 30 * scale;

        bool launchNow = false;
        online.Poll();
        DrawOnline(onlineOpen, scale);
        DrawUpdates(updatesOpen, scale, gameProcess != nullptr || setup.step == 3, quitForUpdate, status, statusError);
        bool openControls = false;
        DrawSettings(settingsOpen, scale, Missing(kVersions[settings.selected]).empty() && !gameProcess, openControls,
                     gameProcess != nullptr || setup.step != 0);
        if (openControls)
        {
            SetEnv("PM_OPEN_CONTROLS", "1"); // the game opens its Controls window (controls_overlay.cpp)
            launchNow = true;
        }
        if (quitForUpdate)
            running = false;
        // pm_net says GO: start that version as host or joiner (pm_net relays port 28100, over Steam or direct).
        if (!online.goRole.empty())
        {
            settings.selected = onlineFor;
            SetEnv("PM_NET", online.goRole.c_str());
            SetEnv("PM_NET_PLAYERS", std::to_string(online.goPlayers).c_str());
            launchNow = true;
            online.goRole.clear();
        }
        const float cardH = 104 * scale, radius = 12 * scale;
        for (int i = 0; i < kCount; i++)
        {
            const Version& v = kVersions[i];
            std::string missing = Missing(v);
            // 0 ready, 1 not set up, 2 this card is being set up (description = current step).
            int state = missing.empty() ? 0 : setup.step && setup.index == i ? 2 : 1;
            if (state == 2)
                missing = setup.step == 3 ? setup.progress : "Pick your files...";
            ImVec2 a(px0, y), b(px1, y + cardH);
            ImGui::SetCursorScreenPos(a);
            ImGui::PushID(i);
            if (ImGui::InvisibleButton("##card", ImVec2(pw, cardH)))
                settings.selected = i;
            bool hovered = ImGui::IsItemHovered();
            if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && state == 0)
                launchNow = true;
            if (ImGui::IsItemFocused())
                settings.selected = i; // keyboard / gamepad navigation
            ImGui::PopID();
            hoverT[i] = Approach(hoverT[i], hovered ? 1.f : 0.f, dt);
            selectT[i] = Approach(selectT[i], settings.selected == i ? 1.f : 0.f, dt);
            const float h = hoverT[i], sel = selectT[i];
            const ImVec4 ac = kAccent[i];
            float lift = (h * 2 + sel * 3) * scale; // hover / select nudge the card right
            a.x += lift, b.x += lift;

            if (sel > 0.01f)
                Glow(dl, a, b, ac, sel, radius, scale);
            dl->AddRectFilled(a, b, IM_COL32(16, 18, 26, int(170 + 40 * sel)), radius);
            dl->AddRectFilledMultiColor(ImVec2(a.x + radius * 0.3f, a.y), ImVec2(b.x - radius * 0.3f, b.y), Col(ac, 0.18f * sel + 0.05f * h), Col(ac, 0.0f), Col(ac, 0.0f), Col(ac, 0.18f * sel + 0.05f * h));
            dl->AddRect(a, b, Col(Mix(ImVec4(1, 1, 1, 0.10f + 0.10f * h), ImVec4(ac.x, ac.y, ac.z, 0.95f), sel)), radius, 0, (1 + sel) * scale);
            // accent bar
            dl->AddRectFilled(ImVec2(a.x + 12 * scale, a.y + 18 * scale), ImVec2(a.x + 16 * scale, b.y - 18 * scale), Col(state == 0 ? ac : ImVec4(0.45f, 0.47f, 0.52f, 1), 0.6f + 0.4f * sel), 2 * scale);

            float tx = a.x + 34 * scale, ty = a.y + 18 * scale;
            TextShadow(dl, fonts.bold, ImVec2(tx, ty), state == 0 ? IM_COL32(248, 249, 252, 255) : IM_COL32(170, 174, 186, 255), v.name, 1.5f * scale);
            ty += fonts.bold->FontSize + 4 * scale;
            dl->AddText(fonts.body, fonts.body->FontSize, ImVec2(tx, ty), IM_COL32(178, 184, 200, 255), state == 0 ? v.desc : missing.c_str());

            // status pill
            std::string pillText = state == 2 && setup.step == 3 ? "SETTING UP  " + std::to_string(setup.pct) + "%" :
                state == 1 && missing.rfind("Updated to", 0) == 0 ? "UPDATE" : kStatusLabel[state];
            const char* label = pillText.c_str();
            if (state == 2 && setup.step == 3)
            {
                // Progress bar along the card bottom + time line, accent fill with a moving sheen.
                const float bx0 = tx, bx1 = b.x - 18 * scale, by0 = b.y - 22 * scale, by1 = by0 + 7 * scale;
                const float f = std::clamp(setup.pct / 100.f, 0.f, 1.f), fx = bx0 + (bx1 - bx0) * f;
                dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), IM_COL32(255, 255, 255, 26), 4 * scale);
                if (f > 0)
                {
                    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(fx, by1), Col(ac, 0.95f), 4 * scale);
                    float sh = bx0 + (fx - bx0) * SDL_fmodf(time * 0.6f, 1.f);
                    dl->AddRectFilledMultiColor(ImVec2(std::max(bx0, sh - 40 * scale), by0), ImVec2(std::min(fx, sh + 40 * scale), by1),
                        IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 90), IM_COL32(255, 255, 255, 90), IM_COL32(255, 255, 255, 0));
                }
                std::string times = BuildTimes();
                dl->AddText(fonts.small, fonts.small->FontSize, ImVec2(bx0, by0 - fonts.small->FontSize - 4 * scale), IM_COL32(150, 156, 172, 255), times.c_str());
            }
            ImVec2 ts = fonts.small->CalcTextSizeA(fonts.small->FontSize, FLT_MAX, 0, label);
            ImVec2 pb(b.x - 18 * scale, a.y + 18 * scale), pa(pb.x - ts.x - 20 * scale, pb.y);
            pb.y += ts.y + 8 * scale;
            ImVec4 pc = state == 0 ? ImVec4(0.30f, 0.85f, 0.52f, 1) : state == 1 ? ImVec4(0.95f, 0.70f, 0.30f, 1) : ImVec4(0.95f, 0.42f, 0.36f, 1);
            dl->AddRectFilled(pa, pb, Col(pc, 0.16f), 20 * scale);
            dl->AddRect(pa, pb, Col(pc, 0.55f), 20 * scale);
            dl->AddText(fonts.small, fonts.small->FontSize, ImVec2(pa.x + 10 * scale, pa.y + 4 * scale), Col(pc), label);
            y += cardH + 16 * scale;
        }

        // Bottom bar: options left, Play right, status above.
        const Version& sel = kVersions[settings.selected];
        bool ready = Missing(sel).empty();
        const bool canSetUp = !ready && setup.step == 0; // the button sets the game up instead
        const bool active = ready || canSetUp;
        const float barY = H - 92 * scale;
        if (!status.empty())
        {
            ImGui::SetCursorScreenPos(ImVec2(px0, barY - 58 * scale));
            ImGui::PushTextWrapPos(px1);
            ImGui::PushStyleColor(ImGuiCol_Text, statusError ? ImVec4(1, 0.55f, 0.48f, 1) : ImVec4(0.7f, 0.74f, 0.82f, 1));
            ImGui::TextWrapped("%s", status.c_str());
            ImGui::PopStyleColor();
            ImGui::PopTextWrapPos();
        }
        ImGui::PushFont(fonts.body);
        ImGui::SetCursorScreenPos(ImVec2(px0, barY - 8 * scale));
        ImGui::Checkbox("Fullscreen", &settings.fullscreen);
        ImGui::SameLine(0, 24 * scale);
        if (ImGui::Button("Online..."))
            onlineOpen = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Steam rooms: public or private rooms, invites, spectators.");
        ImGui::SameLine(0, 16 * scale);
        // Netplay: straight to direct play (join code or address, no Steam) in the same panel.
        if (ImGui::Button("Netplay..."))
        {
            using S = net::LobbyClient;
            if (online.state != S::Off && !online.direct && online.state != S::Hosting && online.state != S::Joined)
                online.Stop(); // signed in to Steam but in no room: switch
            if (online.state == S::Off)
            {
                onlineFor = settings.selected;
                online.tag = S::MakeTag(kVersions[onlineFor].id, ExePath(kVersions[onlineFor]));
                online.Start(root / "runtime" / PM_BUILD_DIR / net::kPmNetName, root / "logs" / "pm_net.log", true);
            }
            onlineOpen = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Play online with a join code or an address. No Steam needed.");
        ImGui::SameLine(0, 16 * scale);
        AddToSteamButton(status, statusError);
        ImGui::SetCursorScreenPos(ImVec2(px0, barY + 30 * scale));
        {
            const bool avail = updater.state == upd::Updater::Available;
            if (avail)
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.55f, 0.30f, 1));
            ImGui::BeginDisabled(managed); // RecompLauncher brings the updates
            if (ImGui::Button(avail ? "Update available!" : "Updates..."))
                updatesOpen = true;
            ImGui::EndDisabled();
            if (avail)
                ImGui::PopStyleColor();
        }
        ImGui::SameLine(0, 16 * scale);
        if (ImGui::Button("Settings..."))
            settingsOpen = true, LoadMixer(); // the game's F10 menu may have changed settings.ini
        ImGui::SameLine(0, 16 * scale);
        if (ImGui::Button("Collect logs"))
        {
            std::string err;
            if (CollectLogs(err))
#ifdef _WIN32
                status = "Saved ProjectNexus-logs.zip on your Desktop. Send it to the developer with what happened.", statusError = false;
#else
                status = "Saved ProjectNexus-logs.tar.gz (Desktop or home folder). Send it to the developer with what happened.", statusError = false;
#endif
            else
                status = err, statusError = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Zips the game, set up and online logs onto your Desktop, for bug reports.");
        ImGui::PopFont();

        const ImVec2 bs(230 * scale, 60 * scale);
        ImVec2 ba(px1 - bs.x, barY), bb(px1, barY + bs.y);
        ImGui::SetCursorScreenPos(ba);
        bool setUpNow = false;
        ImGui::BeginDisabled(!active);
        if (ImGui::InvisibleButton("##play", bs))
            (ready ? launchNow : setUpNow) = true;
        bool playHovered = ImGui::IsItemHovered();
        bool playHeld = ImGui::IsItemActive();
        ImGui::EndDisabled();
        playHover = Approach(playHover, playHovered && active ? 1.f : 0.f, dt);
        if (active)
        {
            float pulse = 0.55f + 0.45f * (0.5f + 0.5f * SDL_sinf(time * 2.6f));
            Glow(dl, ba, bb, accent, pulse * (0.7f + 0.3f * playHover), 12 * scale, scale);
            ImVec4 top = Mix(accent, ImVec4(1, 1, 1, 1), 0.18f + 0.12f * playHover), bot = Mix(accent, ImVec4(0, 0, 0, 1), playHeld ? 0.35f : 0.15f);
            dl->AddRectFilled(ba, bb, Col(bot), 12 * scale);
            dl->AddRectFilledMultiColor(ImVec2(ba.x + 6 * scale, ba.y), ImVec2(bb.x - 6 * scale, ba.y + bs.y * 0.5f), Col(top, 0.9f), Col(top, 0.9f), Col(top, 0.0f), Col(top, 0.0f));
            dl->AddRect(ba, bb, IM_COL32(255, 255, 255, int(60 + 60 * playHover)), 12 * scale, 0, 1.5f * scale);
            // light sweep across the button
            float sweep = SDL_fmodf(time * 0.45f, 1.6f) - 0.3f;
            float sx = ba.x + bs.x * sweep;
            if (sweep > 0 && sweep < 1)
                dl->AddRectFilledMultiColor(ImVec2(sx - 30 * scale, ba.y + 2 * scale), ImVec2(sx + 30 * scale, bb.y - 2 * scale), IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 40), IM_COL32(255, 255, 255, 40), IM_COL32(255, 255, 255, 0));
        }
        else
        {
            dl->AddRectFilled(ba, bb, IM_COL32(40, 42, 50, 220), 12 * scale);
            dl->AddRect(ba, bb, IM_COL32(255, 255, 255, 30), 12 * scale);
        }
        const bool rebuild = Missing(sel).rfind("Updated to", 0) == 0;
        const char* playText = ready ? "PLAY" : !canSetUp ? "SETTING UP..." : rebuild ? "UPDATE GAME" : "SET UP";
        ImVec2 pts = fonts.button->CalcTextSizeA(fonts.button->FontSize, FLT_MAX, 0, playText);
        TextShadow(dl, fonts.button, ImVec2(ba.x + (bs.x - pts.x) * 0.5f, ba.y + (bs.y - pts.y) * 0.5f - 1 * scale),
            active ? IM_COL32(255, 255, 255, 255) : IM_COL32(140, 144, 156, 255), playText, 1.5f * scale);

        // Footer hint, with the installed version (VERSION) first.
        const std::string footer = (appVersion == "dev" ? std::string("dev build") : "v" + appVersion) +
            (padConnected ? "  \xC2\xB7  Controller: A play, X settings, Y online, B back"
                          : "  \xC2\xB7  Double-click or Enter to play  \xC2\xB7  game output: logs/");
        dl->AddText(fonts.small, fonts.small->FontSize, ImVec2(px0, H - 24 * scale), IM_COL32(120, 126, 142, 255),
            footer.c_str());

        if (active && ImGui::IsKeyPressed(ImGuiKey_Enter, false) && !ImGui::IsAnyItemActive())
            (ready ? launchNow : setUpNow) = true;
        // Pad buttons (only while this window has focus and no game runs: the game owns the pad then).
        if (!gameProcess && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS))
            for (int btn : padButtons)
            {
                if (btn == SDL_GAMEPAD_BUTTON_EAST && setup.step != 4)
                    settingsOpen = onlineOpen = updatesOpen = false;
                if (panelOpen)
                {
                    // Down and up queued together: ImGui trickles them over two frames, i.e. one key press.
                    const ImGuiKey k = btn == SDL_GAMEPAD_BUTTON_DPAD_UP ? ImGuiKey_UpArrow
                                     : btn == SDL_GAMEPAD_BUTTON_DPAD_DOWN ? ImGuiKey_DownArrow
                                     : btn == SDL_GAMEPAD_BUTTON_DPAD_LEFT ? ImGuiKey_LeftArrow
                                     : btn == SDL_GAMEPAD_BUTTON_DPAD_RIGHT ? ImGuiKey_RightArrow
                                     : btn == SDL_GAMEPAD_BUTTON_SOUTH ? ImGuiKey_Space : ImGuiKey_None;
                    if (k != ImGuiKey_None)
                        io.AddKeyEvent(k, true), io.AddKeyEvent(k, false);
                    continue;
                }
                if (btn == SDL_GAMEPAD_BUTTON_DPAD_UP || btn == SDL_GAMEPAD_BUTTON_DPAD_DOWN)
                    settings.selected = (settings.selected + (btn == SDL_GAMEPAD_BUTTON_DPAD_UP ? kCount - 1 : 1)) % kCount;
                else if ((btn == SDL_GAMEPAD_BUTTON_SOUTH || btn == SDL_GAMEPAD_BUTTON_START) && active)
                    (ready ? launchNow : setUpNow) = true;
                else if (btn == SDL_GAMEPAD_BUTTON_WEST)
                    settingsOpen = true, LoadMixer();
                else if (btn == SDL_GAMEPAD_BUTTON_NORTH)
                    onlineOpen = true;
                else if (btn == SDL_GAMEPAD_BUTTON_BACK)
                    updatesOpen = !managed;
            }
        padButtons.clear();
        ImGui::End();
        ImGui::PopStyleVar();
        DrawModChoice(window, scale, fonts.bold); // on top of the launcher window

        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 8, 9, 14, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);

        if (setUpNow && canSetUp)
        {
            SaveSettings();
            setup.index = settings.selected;
            setup.wbfs.clear(), setup.mod.clear();
            status = "Pick your files. They stay on this PC; nothing is uploaded.", statusError = false;
            if (!HaveDisc())
                PickDisc(window);
            else if (!HaveMod(sel))
                setup.step = 4;
            else
            {
                std::string err;
                if (!StartBuild(err))
                    status = err, statusError = true;
                else
                    status = "Building on this PC. You can minimize this window; closing it does not stop the build.";
            }
        }
        if (launchNow && ready)
        {
            SaveSettings();
            std::string err;
            const bool ok = Launch(settings.selected, err);
            SetEnv("PM_NET", nullptr); // only an online launch plays online
            SetEnv("PM_NET_PLAYERS", nullptr);
            SetEnv("PM_OPEN_CONTROLS", nullptr);
            if (ok)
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
    if (art.tex)
        SDL_DestroyTexture(art.tex);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
