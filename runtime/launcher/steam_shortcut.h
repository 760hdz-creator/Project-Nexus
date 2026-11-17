// "Add to Steam": a non-Steam game shortcut for the launcher in every local Steam account's
// userdata/<id>/config/shortcuts.vdf (binary KeyValues), plus library art in config/grid.
// Steam only reads that file at start and rewrites it when it exits, so Steam is shut down first
// (steam -shutdown) and started again afterwards. Windows and Linux (native or Flatpak Steam).
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cstdlib>
extern char** environ;
#endif
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace steamsc
{
namespace fs = std::filesystem;

inline std::string U8(const fs::path& p)
{
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

#ifdef _WIN32
inline fs::path SteamDir()
{
    wchar_t buf[MAX_PATH];
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS)
        return fs::path(buf);
    return {};
}

inline bool SteamInstalled(const fs::path& steam) { return !steam.empty() && fs::exists(steam / "steam.exe"); }

inline bool SteamRunning()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e{ sizeof(e) };
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        if (_wcsicmp(e.szExeFile, L"steam.exe") == 0)
            found = true;
    CloseHandle(snap);
    return found;
}

// shutdown = true: "steam -shutdown"; false: start Steam (detached).
inline void RunSteam(const fs::path& steam, bool shutdown)
{
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + (steam / "steam.exe").wstring() + L"\"" + (shutdown ? L" -shutdown" : L"");
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, shutdown ? 0 : DETACHED_PROCESS, nullptr,
                       shutdown ? nullptr : steam.c_str(), &si, &pi))
        CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
}
#else
inline fs::path Home()
{
    const char* h = std::getenv("HOME");
    return h ? fs::path(h) : fs::path();
}

inline fs::path FlatpakSteamDir() { return Home() / ".var/app/com.valvesoftware.Steam/.local/share/Steam"; }

// Native Steam (~/.steam/steam is a link to the real dir; ~/.local/share/Steam on most distros), else Flatpak.
inline fs::path SteamDir()
{
    std::error_code ec;
    for (const fs::path& d : { Home() / ".steam/steam", Home() / ".local/share/Steam", FlatpakSteamDir() })
        if (fs::is_directory(d / "userdata", ec))
            return fs::canonical(d, ec);
    return {};
}

inline bool SteamInstalled(const fs::path& steam) { return !steam.empty(); }

// The client process is named "steam" (also on a Steam Deck and in the Flatpak).
inline bool SteamRunning()
{
    std::error_code ec;
    for (const auto& p : fs::directory_iterator("/proc", ec))
    {
        std::ifstream f(p.path() / "comm");
        std::string name;
        if (f && std::getline(f, name) && name == "steam")
            return true;
    }
    return false;
}

inline void RunSteam(const fs::path& steam, bool shutdown)
{
    std::error_code ec;
    const bool flatpak = fs::equivalent(steam, FlatpakSteamDir(), ec);
    std::vector<std::string> args = flatpak ? std::vector<std::string>{ "flatpak", "run", "com.valvesoftware.Steam" }
                                            : std::vector<std::string>{ "steam" };
    if (shutdown)
        args.push_back("-shutdown");
    std::vector<char*> argv;
    for (std::string& a : args)
        argv.push_back(a.data());
    argv.push_back(nullptr);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    if (!shutdown)
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID); // Steam outlives the launcher
    pid_t pid = 0;
    if (posix_spawnp(&pid, argv[0], nullptr, &attr, argv.data(), environ) == 0)
    {
        if (shutdown)
            waitpid(pid, nullptr, 0); // "-shutdown" only signals the running client and returns
        else
            std::thread([pid] { waitpid(pid, nullptr, 0); }).detach(); // no zombie when it exits
    }
    posix_spawnattr_destroy(&attr);
}
#endif

inline uint32_t Crc32(const std::string& s)
{
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : s)
    {
        c ^= b;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

// Steam's id for a non-Steam shortcut (shortcuts.vdf "appid", grid art file names).
inline uint32_t ShortcutId(const std::string& exeQuoted, const std::string& name) { return Crc32(exeQuoted + name) | 0x80000000u; }

inline void Str(std::string& b, const char* k, const std::string& v) { b += '\x01'; b += k; b += '\0'; b += v; b += '\0'; }
inline void Int(std::string& b, const char* k, uint32_t v)
{
    b += '\x02'; b += k; b += '\0';
    b.append(reinterpret_cast<const char*>(&v), 4);
}

// Adds (or keeps) the shortcut in one shortcuts.vdf. Returns false on a file error.
inline bool AddTo(const fs::path& vdf, const std::string& name, const fs::path& exe, const fs::path& icon, uint32_t& id)
{
    const std::string exeQ = "\"" + U8(exe) + "\"";
    id = ShortcutId(exeQ, name);
    std::string data;
    if (std::ifstream f(vdf, std::ios::binary); f)
        data.assign(std::istreambuf_iterator<char>(f), {});
    if (data.empty())
        data = std::string("\0shortcuts\0\x08\x08", 13);
    if (data.find(exeQ) != std::string::npos)
        return true; // already there
    if (data.size() < 2 || data[data.size() - 1] != '\x08' || data[data.size() - 2] != '\x08')
        return false; // not a shortcuts file we understand: leave it alone
    // Next index: entries are "\0<n>\0" objects at the top level; count "appname" keys (case varies).
    size_t count = 0;
    std::string lower = data;
    for (char& c : lower)
        c = char(tolower((unsigned char)c));
    for (size_t p = 0; (p = lower.find(std::string("\x01" "appname\0", 9), p)) != std::string::npos; ++p)
        ++count;
    std::string e;
    e += '\0';
    e += std::to_string(count);
    e += '\0';
    Int(e, "appid", id);
    Str(e, "AppName", name);
    Str(e, "Exe", exeQ);
    Str(e, "StartDir", "\"" + U8(exe.parent_path()) + "\"");
    Str(e, "icon", U8(icon));
    Str(e, "ShortcutPath", "");
    Str(e, "LaunchOptions", "");
    Int(e, "IsHidden", 0);
    Int(e, "AllowDesktopConfig", 1);
    Int(e, "AllowOverlay", 1);
    Int(e, "OpenVR", 0);
    Int(e, "Devkit", 0);
    Str(e, "DevkitGameID", "");
    Int(e, "DevkitOverrideAppID", 0);
    Int(e, "LastPlayTime", 0);
    Str(e, "FlatpakAppID", "");
    e += '\0';
    e += "tags";
    e += '\0';
    e += '\x08'; // end of tags
    e += '\x08'; // end of entry
    data.insert(data.size() - 2, e); // before the closing "\x08\x08" of "shortcuts" and the file
    fs::create_directories(vdf.parent_path());
    std::ofstream o(vdf, std::ios::binary | std::ios::trunc);
    o.write(data.data(), std::streamsize(data.size()));
    return bool(o);
}

// Whole flow. art: { file, grid suffix } pairs ("" = horizontal capsule, "p" portrait, "_hero", "_logo").
inline std::string AddToSteam(const std::string& name, const fs::path& exe, const fs::path& icon,
                              const std::vector<std::pair<fs::path, std::string>>& art)
{
    const fs::path steam = SteamDir();
    if (!SteamInstalled(steam))
        return "Steam is not installed.";
    const bool wasRunning = SteamRunning();
    if (wasRunning)
    {
        RunSteam(steam, true);
        for (int i = 0; i < 300 && SteamRunning(); i++) // up to 30 s
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (SteamRunning())
            return "Steam did not close. Close Steam yourself, then press Add to Steam again.";
    }
    int accounts = 0;
    std::error_code ec;
    for (const auto& u : fs::directory_iterator(steam / "userdata", ec))
    {
        if (!u.is_directory() || u.path().filename() == "0" || u.path().filename() == "anonymous")
            continue;
        uint32_t id = 0;
        if (!AddTo(u.path() / "config" / "shortcuts.vdf", name, exe, icon, id))
            continue;
        const fs::path grid = u.path() / "config" / "grid";
        fs::create_directories(grid, ec);
        for (const auto& [file, suffix] : art)
            if (fs::exists(file))
                fs::copy_file(file, grid / (std::to_string(id) + suffix + U8(file.extension())),
                              fs::copy_options::overwrite_existing, ec);
        ++accounts;
    }
    if (wasRunning)
        RunSteam(steam, false);
    if (!accounts)
        return "No Steam account found on this PC (sign in to Steam once first).";
    return "Added to Steam" + std::string(wasRunning ? " (Steam restarted)" : "") +
           ". It is in your library as \"" + name + "\".";
}
}
