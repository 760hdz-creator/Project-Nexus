// Steam lobby client (docs/design_online.md phase 3), header-only, shared by the game's in-game Online
// overlay (net/online_overlay.cpp) and the launcher. Steam itself runs in pm_net.exe (netrelay/relay.cpp):
// SteamAPI as app 480 hides the controllers from the process that starts it. This side listens on an
// ephemeral 127.0.0.1 port, starts `pm_net --control <port>` and talks to it in text lines. On "GO" the
// caller starts (or arms) the session as host or joiner on port 28100, or as a spectator (port 28110); pm_net
// relays it over Steam.
// Windows only for now (process start); the rest is plain sockets.
#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#pragma comment(lib, "ws2_32.lib")

namespace net
{
struct LobbyClient
{
    enum State { Off, Starting, Ready, Hosting, Joined } state = Off;
    SOCKET listener = INVALID_SOCKET, ctl = INVALID_SOCKET;
    HANDLE proc = nullptr;
    std::string in, me, message, peerName;
    bool messageError = false, listing = false, watching = false;
    int watchers = 0; // hosting: members watching
    struct Lobby { std::string id, name; int players; bool started; };
    std::vector<Lobby> lobbies;
    std::string goRole; // "host"/"join"/"spectate" once the match should start; the caller takes it
    std::string tag;    // "<game id>:<exe hash>": only identical builds list each other

    // FNV-64 of a file (the game exe: generated code + runtime; different builds would desync).
    static uint64_t FileHash(const std::filesystem::path& file)
    {
        uint64_t h = 1469598103934665603ull;
        std::ifstream f(file, std::ios::binary);
        std::vector<char> buf(1 << 20);
        while (f.read(buf.data(), std::streamsize(buf.size())) || f.gcount())
            for (std::streamsize i = 0; i < f.gcount(); ++i)
                h = (h ^ uint8_t(buf[size_t(i)])) * 1099511628211ull;
        return h;
    }
    // Lobby match key: players only see lobbies with the same key. Installs build the game on each PC, so
    // the exe bytes differ per machine (paths, timestamps): key on the Project Nexus version that built it
    // (nexus_version.txt next to the exe, from tools/nexus_build.py). The C++ is generated identically from
    // the same disc + mod hashes, so the same version plays the same game. Dev builds (no stamp) keep
    // the exe hash.
    static std::string MakeTag(const char* gameId, const std::filesystem::path& exe)
    {
        char t[64];
        std::ifstream f(exe.parent_path() / "nexus_version.txt");
        std::string v;
        if (std::getline(f, v))
        {
            while (!v.empty() && isspace((unsigned char)v.back()))
                v.pop_back();
        }
        if (!v.empty())
            std::snprintf(t, sizeof(t), "%s:v%s", gameId, v.c_str());
        else
            std::snprintf(t, sizeof(t), "%s:%016llx", gameId, (unsigned long long)FileHash(exe));
        return t;
    }

    void Fail(const std::string& text)
    {
        Stop();
        message = text;
        messageError = true;
    }

    void Start(const std::filesystem::path& pmNet, const std::filesystem::path& log)
    {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int len = sizeof(a);
        if (bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(listener, 1) != 0 ||
            getsockname(listener, reinterpret_cast<sockaddr*>(&a), &len) != 0)
            return Fail("Could not open a local port for Steam.");
        u_long nb = 1;
        ioctlsocket(listener, FIONBIO, &nb);
        if (!std::filesystem::exists(pmNet))
            return Fail("pm_net.exe is not built (tools\\build_runtime.bat --target pm_net).");
        std::error_code ec;
        std::filesystem::create_directories(log.parent_path(), ec);
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + pmNet.wstring() + L"\" --control " + std::to_wstring(ntohs(a.sin_port));
        const BOOL ok = CreateProcessW(pmNet.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
            pmNet.parent_path().c_str(), &si, &pi);
        if (out != INVALID_HANDLE_VALUE)
            CloseHandle(out);
        if (!ok)
            return Fail("Could not start pm_net.exe.");
        CloseHandle(pi.hThread);
        proc = pi.hProcess;
        state = Starting;
        message = "Starting Steam...";
        messageError = false;
    }

    // Closes the control link: pm_net leaves the lobby and exits (or keeps relaying a session it started).
    void Stop()
    {
        if (ctl != INVALID_SOCKET)
            closesocket(ctl);
        if (listener != INVALID_SOCKET)
            closesocket(listener);
        ctl = listener = INVALID_SOCKET;
        if (proc)
            CloseHandle(proc);
        proc = nullptr;
        state = Off;
        lobbies.clear();
        peerName.clear();
        message.clear();
        watching = false;
        watchers = 0;
    }

    void Send(const std::string& line)
    {
        if (ctl == INVALID_SOCKET)
            return;
        const std::string s = line + "\n";
        send(ctl, s.data(), int(s.size()), 0);
    }

    void Host() { Send("HOST " + tag); }
    void Refresh() { lobbies.clear(); listing = true; Send("LIST " + tag); }
    void Join(const std::string& id) { watching = false; Send("JOIN " + id); }
    void Watch(const std::string& id) { watching = true; Send("WATCH " + id); }
    void StartMatch() { Send("START"); }
    void Leave() { Send("LEAVE"); state = Ready; peerName.clear(); message.clear(); watching = false; watchers = 0; Refresh(); }

    void Line(const std::string& l)
    {
        const size_t sp = l.find(' ');
        const std::string cmd = l.substr(0, sp), arg = sp == std::string::npos ? "" : l.substr(sp + 1);
        std::vector<std::string> w;
        for (size_t p = 0; p < arg.size();)
        {
            const size_t e = std::min(arg.find(' ', p), arg.size());
            w.push_back(arg.substr(p, e - p));
            p = e + 1;
        }
        auto word = [&](size_t n) { return n < w.size() ? w[n] : std::string(); };
        auto rest = [&](size_t n) { size_t p = 0; for (size_t i = 0; i < n && p != std::string::npos; ++i) { p = arg.find(' ', p); if (p != std::string::npos) ++p; } return p == std::string::npos ? std::string() : arg.substr(p); };
        if (cmd == "ME")
            state = Ready, me = rest(1), message.clear(), Refresh();
        else if (cmd == "HOSTED")
            state = Hosting, message = "Lobby open. Waiting for a player to join...", messageError = false;
        else if (cmd == "LOBBY")
            lobbies.push_back({ word(0), rest(3), std::atoi(word(1).c_str()), word(2) == "1" });
        else if (cmd == "LIST_END")
            listing = false;
        else if (cmd == "JOINED")
            state = Joined, messageError = false,
            message = watching ? "Watching. The match shows here once the host starts it." : "Joined. Waiting for the host to start the match...";
        else if (cmd == "JOIN_FAILED")
            message = "Could not join that lobby (full or gone).", messageError = true;
        else if (cmd == "PEER")
            peerName = rest(1), message = peerName + " joined your lobby.", messageError = false;
        else if (cmd == "PEER_LEFT")
            peerName.clear(), message = "The other player left.", messageError = false;
        else if (cmd == "WATCHER")
            ++watchers, message = rest(1) + " is watching.", messageError = false;
        else if (cmd == "WATCHER_LEFT")
            watchers = std::max(0, watchers - 1);
        else if (cmd == "INVITE")
            Join(arg);
        else if (cmd == "GO")
            goRole = word(0);
        else if (cmd == "ERROR")
            message = arg, messageError = true;
    }

    // Once per frame.
    void Poll()
    {
        if (state == Off)
            return;
        if (ctl == INVALID_SOCKET)
        {
            ctl = accept(listener, nullptr, nullptr);
            if (ctl == INVALID_SOCKET)
            {
                if (proc && WaitForSingleObject(proc, 0) == WAIT_OBJECT_0)
                    Fail("Steam is not available (is the Steam client running?). Details: logs/pm_net.log");
                return;
            }
            u_long nb = 1;
            ioctlsocket(ctl, FIONBIO, &nb);
        }
        char buf[4096];
        for (;;)
        {
            const int k = recv(ctl, buf, sizeof(buf), 0);
            if (k == 0 || (k < 0 && WSAGetLastError() != WSAEWOULDBLOCK))
            {
                const bool went = !goRole.empty();
                const std::string error = messageError ? message : std::string(); // pm_net's last ERROR
                Stop();
                if (!went)
                    message = error.empty() ? "Steam closed. Details: logs/pm_net.log" : error + " (is the Steam client running?)",
                    messageError = true;
                return;
            }
            if (k < 0)
                break;
            in.append(buf, size_t(k));
        }
        for (size_t nl; (nl = in.find('\n')) != std::string::npos; in.erase(0, nl + 1))
            Line(in.substr(0, nl));
    }
};
} // namespace net
#endif
