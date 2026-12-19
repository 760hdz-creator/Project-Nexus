// Steam lobby client (docs/design_online.md phase 3), header-only, shared by the game's in-game Online
// overlay (net/online_overlay.cpp) and the launcher. Steam itself runs in pm_net.exe (netrelay/relay.cpp):
// SteamAPI as app 480 hides the controllers from the process that starts it. This side listens on an
// ephemeral 127.0.0.1 port, starts `pm_net --control <port>` and talks to it in text lines. On "GO" the
// caller starts (or arms) the session as host or joiner on port 28100, or as a spectator (port 28110); pm_net
// relays it over Steam.
// Direct play (netrelay/direct.inl), the second way: Start(..., true) runs `pm_net --direct-control <port>`, no
// Steam: the host gets a join code (or gives its address), joiners type it. Same GO and the same game session.
// Windows and Linux (fork/exec + POSIX sockets under the winsock names).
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
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#endif
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace net
{
#ifdef _WIN32
using LcSocket = SOCKET;
constexpr LcSocket kLcNoSocket = INVALID_SOCKET;
inline void LcClose(LcSocket s) { closesocket(s); }
inline void LcNonBlocking(LcSocket s) { u_long nb = 1; ioctlsocket(s, FIONBIO, &nb); }
inline bool LcWouldBlock() { return WSAGetLastError() == WSAEWOULDBLOCK; }
// The control sockets stay out of child processes. Inherited (the launcher starts the game, the game starts its own
// pm_net, both with handle inheritance for the log file), a copy kept the link open after Stop() or after this
// process ended, so the pm_net on the other end never saw it close and never exited.
inline void LcNoInherit(LcSocket s) { SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0); }
constexpr const char* kPmNetName = "pm_net.exe";
#else
using LcSocket = int;
constexpr LcSocket kLcNoSocket = -1;
inline void LcClose(LcSocket s) { close(s); }
inline void LcNonBlocking(LcSocket s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK); }
inline bool LcWouldBlock() { return errno == EWOULDBLOCK || errno == EAGAIN; }
inline void LcNoInherit(LcSocket s) { fcntl(s, F_SETFD, fcntl(s, F_GETFD) | FD_CLOEXEC); } // see the Windows one
constexpr const char* kPmNetName = "pm_net";
#endif

struct LobbyClient
{
    enum State { Off, Starting, Ready, Hosting, Joined } state = Off;
    LcSocket listener = kLcNoSocket, ctl = kLcNoSocket;
#ifdef _WIN32
    HANDLE proc = nullptr;
#else
    pid_t proc = -1;
#endif
    std::string in, me, message, peerName;
    bool messageError = false, listing = false, watching = false;
    int watchers = 0; // hosting: members watching
    struct Lobby { std::string id, name; int players; bool started; };
    std::vector<Lobby> lobbies;
    // Room (docs/design_online.md "Rooms"): pm_net sends the whole member list on every change.
    struct Member { std::string id, name; int slot; }; // slot 1 host, 2 P2, 0 watching
    std::vector<Member> members, roomNext;
    bool roomPrivate = false;
    std::string roomCode;                               // private rooms: 6 characters, shown as ABC-DEF
    struct Friend { std::string id, name; bool inApp; };
    std::vector<Friend> friends, friendsNext;
    bool friendsLoading = false;
    std::string goRole; // "host"/"join"/"spectate" once the match should start; the caller takes it
    int goPlayers = 2;  // host: players in the session (GO host <peer> <players>)
    std::string tag;    // "<game id>:<exe hash>": only identical builds list each other
    // Direct play
    bool direct = false;          // this client runs pm_net --direct-control
    bool directUpnp = false;      // host: the router forwarded the port
    std::string directLan, directNat; // host: "address:port" on the local network; open|symmetric|unknown
    std::string directMyCode;     // joiner: its own code, for the host's "Let in"
    bool directJoining = false;   // joiner: connecting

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
    // Linux builds add ":linux": another compiler and libm can round floats differently, and a cross-OS
    // rollback test (PM_NET_LAG=40) desynced in 1 of 4 runs. Windows keeps the old tag, so Windows players
    // of one version still match each other. Drop the suffix once cross-OS play is proven deterministic.
    static std::string MakeTag(const char* gameId, const std::filesystem::path& exe)
    {
#ifdef _WIN32
        const char* os = "";
#else
        const char* os = ":linux";
#endif
        char t[80];
        std::ifstream f(exe.parent_path() / "nexus_version.txt");
        std::string v;
        if (std::getline(f, v))
        {
            while (!v.empty() && isspace((unsigned char)v.back()))
                v.pop_back();
        }
        if (!v.empty())
            std::snprintf(t, sizeof(t), "%s:v%s%s", gameId, v.c_str(), os);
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

    void Start(const std::filesystem::path& pmNet, const std::filesystem::path& log, bool directMode = false)
    {
        direct = directMode;
        const char* const mode = direct ? "--direct-control" : "--control";
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        int len = sizeof(sockaddr_in);
#else
        socklen_t len = sizeof(sockaddr_in);
#endif
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(listener, 1) != 0 ||
            getsockname(listener, reinterpret_cast<sockaddr*>(&a), &len) != 0)
            return Fail("Could not open a local port for the online helper.");
        LcNonBlocking(listener);
        LcNoInherit(listener);
        if (!std::filesystem::exists(pmNet))
            return Fail(std::string(kPmNetName) + " is not built (cmake --build <build dir> --target pm_net).");
        std::error_code ec;
        std::filesystem::create_directories(log.parent_path(), ec);
#ifndef _WIN32
        const std::string exe = pmNet.string(), port = std::to_string(ntohs(a.sin_port)), logPath = log.string(),
                          dir = pmNet.parent_path().string();
        const bool big = std::filesystem::file_size(log, ec) > (1u << 20) && !ec; // appended (see Windows below)
        proc = fork();
        if (proc == 0)
        {
            int fd = open(logPath.c_str(), O_WRONLY | O_CREAT | (big ? O_TRUNC : O_APPEND), 0644);
            if (fd >= 0)
                dup2(fd, 1), dup2(fd, 2), close(fd);
            if (chdir(dir.c_str()) == 0)
                execl(exe.c_str(), exe.c_str(), mode, port.c_str(), (char*)nullptr);
            _exit(127);
        }
        if (proc < 0)
            return Fail("Could not start pm_net.");
#else
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        // Appended and shared: the launcher's pm_net and a game's pm_net both write this file. Opened for one
        // writer it failed for the second one, which then ran with no log at all. Starts over past 1 MB.
        const bool big = std::filesystem::file_size(log, ec) > (1u << 20) && !ec;
        HANDLE out = CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
            big ? CREATE_ALWAYS : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + pmNet.wstring() + (direct ? L"\" --direct-control " : L"\" --control ") + std::to_wstring(ntohs(a.sin_port));
        const BOOL ok = CreateProcessW(pmNet.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
            pmNet.parent_path().c_str(), &si, &pi);
        if (out != INVALID_HANDLE_VALUE)
            CloseHandle(out);
        if (!ok)
            return Fail("Could not start pm_net.exe.");
        CloseHandle(pi.hThread);
        proc = pi.hProcess;
#endif
        state = Starting;
        message = direct ? "Starting..." : "Starting Steam...";
        messageError = false;
    }

    // Closes the control link: pm_net leaves the lobby and exits (or keeps relaying a session it started).
    void Stop()
    {
        if (ctl != kLcNoSocket)
            LcClose(ctl);
        if (listener != kLcNoSocket)
            LcClose(listener);
        ctl = listener = kLcNoSocket;
#ifdef _WIN32
        if (proc)
            CloseHandle(proc);
        proc = nullptr;
#else
        if (proc > 0) // pm_net may keep relaying a started session: reap it whenever it exits
            std::thread([p = proc] { int st; waitpid(p, &st, 0); }).detach();
        proc = -1;
#endif
        state = Off;
        lobbies.clear();
        peerName.clear();
        message.clear();
        members.clear();
        friends.clear();
        roomCode.clear();
        roomPrivate = false;
        watching = false;
        watchers = 0;
        directLan.clear(), directNat.clear(), directMyCode.clear();
        directUpnp = directJoining = false;
    }

    void Send(const std::string& line)
    {
        if (ctl == kLcNoSocket)
            return;
        const std::string s = line + "\n";
#ifdef MSG_NOSIGNAL
        send(ctl, s.data(), int(s.size()), MSG_NOSIGNAL);
#else
        send(ctl, s.data(), int(s.size()), 0);
#endif
    }

    void Host(bool priv = false) { Send("HOST " + tag + (priv ? " priv" : " pub")); }
    void Refresh() { lobbies.clear(); listing = true; Send("LIST " + tag); }
    void Join(const std::string& id) { watching = false; Send("JOIN " + id); }
    void JoinCode(const std::string& code) { watching = false; message = "Looking for room " + code + "..."; messageError = false; Send("CODE " + tag + " " + code); }
    void Watch(const std::string& id) { watching = true; Send("WATCH " + id); }
    void StartMatch() { Send("START"); }
    void HostDirect(int port) { message = "Opening the room...", messageError = false; Send("DHOST " + tag + " " + std::to_string(port)); }
    void JoinDirect(const std::string& target) { directMyCode.clear(), directJoining = true, messageError = false; Send("DJOIN " + tag + " " + target); }
    void LetIn(const std::string& code) { Send("LETIN " + code); }
    void Kick(const std::string& id) { Send("KICK " + id); }
    void LoadFriends() { friendsNext.clear(); friendsLoading = true; Send("FRIENDS"); }
    void InviteTo(const std::string& id, const std::string& name) { Send("INVITE_TO " + id); message = "Invite sent to " + name + "."; messageError = false; }
    void Leave()
    {
        Send("LEAVE");
        state = Ready, peerName.clear(), message.clear(), watching = false, watchers = 0;
        members.clear(), roomCode.clear(), roomPrivate = false;
        directLan.clear(), directNat.clear(), directMyCode.clear(), directUpnp = directJoining = false;
        Refresh();
    }
    // "K7QF2M" -> "K7Q-F2M" (direct play codes come with their dash)
    static std::string ShowCode(const std::string& c) { return c.size() == 6 ? c.substr(0, 3) + "-" + c.substr(3) : c; }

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
            state = Ready, me = rest(1), message.clear(), Send("TAG " + tag), Refresh();
        else if (cmd == "HOSTED")
            state = Hosting, roomCode = word(1), roomPrivate = !roomCode.empty(), messageError = false,
            message = roomPrivate ? "Private room open. Give your friends the code or invite them." : "Room open. Waiting for a player to join...";
        else if (cmd == "DHOSTED")
            state = Hosting, roomPrivate = true, roomCode = word(0) == "-" ? std::string() : word(0), directLan = word(1),
            directUpnp = word(2) == "1", directNat = word(3), messageError = false;
        else if (cmd == "MYCODE")
            directMyCode = word(0);
        else if (cmd == "NOTE")
            message = arg, messageError = false;
        else if (cmd == "ROOM" && direct && state == Joined)
            roomNext.clear(); // a joiner has no code to show
        else if (cmd == "ROOM")
            roomPrivate = word(0) == "priv", roomCode = word(1) == "-" ? std::string() : word(1), roomNext.clear();
        else if (cmd == "MEMBER")
            roomNext.push_back({ word(0), rest(2), std::atoi(word(1).c_str()) });
        else if (cmd == "ROOM_END")
        {
            members = roomNext;
            peerName.clear();
            for (const Member& m : members)
                if (m.slot == 2)
                    peerName = m.name;
        }
        else if (cmd == "FRIEND")
            friendsNext.push_back({ word(0), rest(2), word(1) == "1" });
        else if (cmd == "FRIENDS_END")
        {
            friends = friendsNext, friendsLoading = false;
            std::stable_sort(friends.begin(), friends.end(), [](const Friend& a, const Friend& b) { return a.inApp > b.inApp; });
        }
        else if (cmd == "CODE_NOT_FOUND")
            message = "No room with that code. Check the code, and that you both have the same game and Project Nexus version.",
            messageError = true;
        else if (cmd == "KICKED")
            state = Ready, members.clear(), peerName.clear(), roomCode.clear(), message = "The host removed you from the room.",
            messageError = true, Refresh();
        else if (cmd == "LOBBY")
            lobbies.push_back({ word(0), rest(3), std::atoi(word(1).c_str()), word(2) == "1" });
        else if (cmd == "LIST_END")
            listing = false;
        else if (cmd == "JOINED")
            state = Joined, messageError = false, directJoining = false,
            message = watching ? "Watching. The match shows here once the host starts it." : "In the room. Waiting for the host to start...";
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
            goRole = word(0), goPlayers = word(0) == "host" && !word(2).empty() ? std::atoi(word(2).c_str()) : 2;
        else if (cmd == "ERROR")
        {
            message = arg, messageError = true, directJoining = false;
            if (direct && state == Joined) // the room is gone
                state = Ready, members.clear(), peerName.clear();
        }
    }

    // Once per frame.
    void Poll()
    {
        if (state == Off)
            return;
        if (ctl == kLcNoSocket)
        {
            ctl = accept(listener, nullptr, nullptr);
            if (ctl != kLcNoSocket)
                LcNoInherit(ctl);
            if (ctl == kLcNoSocket)
            {
#ifdef _WIN32
                const bool exited = proc && WaitForSingleObject(proc, 0) == WAIT_OBJECT_0;
#else
                int st = 0;
                const bool exited = proc > 0 && waitpid(proc, &st, WNOHANG) == proc;
                if (exited)
                    proc = -1;
#endif
                if (exited)
                    Fail(direct ? "The online helper (pm_net) closed. Details: logs/pm_net.log"
                                : "Steam is not available (is the Steam client running?). Details: logs/pm_net.log");
                return;
            }
            LcNonBlocking(ctl);
        }
        char buf[4096];
        for (;;)
        {
            const int k = int(recv(ctl, buf, sizeof(buf), 0));
            if (k == 0 || (k < 0 && !LcWouldBlock()))
            {
                const bool went = !goRole.empty(), wasDirect = direct;
                const std::string error = messageError ? message : std::string(); // pm_net's last ERROR
                Stop();
                if (!went && wasDirect)
                    message = error.empty() ? "The online helper (pm_net) closed. Details: logs/pm_net.log" : error, messageError = true;
                else if (!went)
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
