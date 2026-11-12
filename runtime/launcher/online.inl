// Launcher Online panel (docs/design_online.md phase 3), included by launcher.cpp inside its anonymous namespace.
// Steam runs in pm_net.exe (runtime/build), never here or in the game: SteamAPI as app 480 hides the controllers
// from the process that starts it. The launcher listens on an ephemeral 127.0.0.1 port, starts
// `pm_net --control <port>` and talks to it in text lines (netrelay/relay.cpp has the protocol). On "GO" the
// game starts with PM_NET=host|join on port 28100; pm_net relays that stream to the other player over Steam.
#ifdef _WIN32
#include <winsock2.h>
#pragma comment(lib, "ws2_32.lib")

struct Online
{
    enum State { Off, Starting, Ready, Hosting, Joined } state = Off;
    SOCKET listener = INVALID_SOCKET, ctl = INVALID_SOCKET;
    HANDLE proc = nullptr;
    std::string in, me, message, peerName, lobbyOwner;
    bool messageError = false, listing = false;
    struct Lobby { std::string id, name; int members; };
    std::vector<Lobby> lobbies;
    std::string goRole; // "host"/"join" once the match should start (main loop launches the game)
    uint64_t buildHash[kCount] = {};

    // Lobbies only list builds with the same exe (generated code + runtime): different builds would desync.
    std::string Tag(int index)
    {
        if (!buildHash[index])
        {
            uint64_t h = 1469598103934665603ull;
            std::ifstream f(ExePath(kVersions[index]), std::ios::binary);
            std::vector<char> buf(1 << 20);
            while (f.read(buf.data(), std::streamsize(buf.size())) || f.gcount())
                for (std::streamsize i = 0; i < f.gcount(); ++i)
                    h = (h ^ uint8_t(buf[size_t(i)])) * 1099511628211ull;
            buildHash[index] = h;
        }
        char t[64];
        std::snprintf(t, sizeof(t), "%s:%016llx", kVersions[index].id, (unsigned long long)buildHash[index]);
        return t;
    }

    void Fail(const std::string& text)
    {
        message = text;
        messageError = true;
        Stop();
    }

    void Start()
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
        const fs::path exe = root / "runtime" / "build" / "pm_net.exe";
        if (!fs::exists(exe))
            return Fail("pm_net.exe is not built (tools\\build_runtime.bat --target pm_net).");
        fs::create_directories(root / "logs");
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        HANDLE out = CreateFileW((root / "logs" / "pm_net.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + exe.wstring() + L"\" --control " + std::to_wstring(ntohs(a.sin_port));
        const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
            exe.parent_path().c_str(), &si, &pi);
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

    void Stop()
    {
        if (ctl != INVALID_SOCKET)
            closesocket(ctl); // pm_net leaves the lobby and exits (or keeps relaying a running game)
        if (listener != INVALID_SOCKET)
            closesocket(listener);
        ctl = listener = INVALID_SOCKET;
        if (proc)
            CloseHandle(proc);
        proc = nullptr;
        state = Off;
        lobbies.clear();
        peerName.clear();
    }

    void Send(const std::string& line)
    {
        if (ctl == INVALID_SOCKET)
            return;
        const std::string s = line + "\n";
        send(ctl, s.data(), int(s.size()), 0);
    }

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
        auto rest = [&](int n) { size_t p = 0; for (int i = 0; i < n && p != std::string::npos; ++i) { p = arg.find(' ', p); if (p != std::string::npos) ++p; } return p == std::string::npos ? std::string() : arg.substr(p); };
        if (cmd == "ME")
            state = Ready, me = rest(1), message.clear(), Send("LIST " + Tag(settings.selected)), listing = true;
        else if (cmd == "HOSTED")
            state = Hosting, message = "Lobby open. Waiting for a player to join...", messageError = false;
        else if (cmd == "LOBBY")
            lobbies.push_back({ word(0), rest(2), std::atoi(word(1).c_str()) });
        else if (cmd == "LIST_END")
            listing = false;
        else if (cmd == "JOINED")
            state = Joined, message = "Joined. Waiting for the host to start the match...", messageError = false;
        else if (cmd == "JOIN_FAILED")
            message = "Could not join that lobby (full or gone).", messageError = true;
        else if (cmd == "PEER")
            peerName = rest(1), message = peerName + " joined your lobby.", messageError = false;
        else if (cmd == "PEER_LEFT")
            peerName.clear(), message = "The other player left.", messageError = false;
        else if (cmd == "INVITE")
            Send("JOIN " + arg);
        else if (cmd == "GO")
            goRole = word(0);
        else if (cmd == "ERROR")
            message = arg, messageError = true;
    }

    // Once per launcher frame.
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
                if (goRole.empty() && message.empty())
                    message = "Steam closed. Details: logs/pm_net.log", messageError = true;
                Stop();
                return;
            }
            if (k < 0)
                break;
            in.append(buf, size_t(k));
        }
        for (size_t nl; (nl = in.find('\n')) != std::string::npos; in.erase(0, nl + 1))
            Line(in.substr(0, nl));
    }

    // The panel; true while it is open.
    bool Draw(bool& open, float scale)
    {
        if (!open)
            return false;
        ImGui::SetNextWindowSize(ImVec2(560 * scale, 420 * scale), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::Begin("Online (Steam)", &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings))
        {
            ImGui::End();
            return open;
        }
        ImGui::TextWrapped("Game: %s. Both players need the same build.", kVersions[settings.selected].name);
        ImGui::Separator();
        if (state == Off)
        {
            ImGui::TextWrapped("Play a 1 vs 1 rollback match with another player over Steam. The Steam client must be running.");
            if (ImGui::Button("Connect to Steam"))
                Start();
        }
        else if (state == Starting)
            ImGui::TextUnformatted("Starting Steam...");
        else
        {
            ImGui::Text("Signed in as %s", me.c_str());
            if (state == Ready)
            {
                if (ImGui::Button("Host a lobby"))
                    Send("HOST " + Tag(settings.selected));
                ImGui::SameLine();
                ImGui::BeginDisabled(listing);
                if (ImGui::Button(listing ? "Searching..." : "Refresh"))
                    lobbies.clear(), listing = true, Send("LIST " + Tag(settings.selected));
                ImGui::EndDisabled();
                ImGui::BeginChild("##lobbies", ImVec2(0, 180 * scale), ImGuiChildFlags_Borders);
                if (lobbies.empty() && !listing)
                    ImGui::TextDisabled("No open lobbies for this game and build.");
                for (const Lobby& l : lobbies)
                {
                    ImGui::PushID(l.id.c_str());
                    ImGui::BeginDisabled(l.members >= 2);
                    if (ImGui::Button("Join"))
                        Send("JOIN " + l.id);
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    ImGui::Text("%s  (%d/2)", l.name.c_str(), l.members);
                    ImGui::PopID();
                }
                ImGui::EndChild();
            }
            else
            {
                if (state == Hosting)
                {
                    ImGui::BeginDisabled(peerName.empty());
                    if (ImGui::Button("Start match"))
                        Send("START");
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                }
                if (ImGui::Button("Leave"))
                    Send("LEAVE"), state = Ready, peerName.clear(), message.clear(), lobbies.clear(), listing = true,
                    Send("LIST " + Tag(settings.selected));
            }
            ImGui::Separator();
            ImGui::TextWrapped("In the game: Versus, pick your fighter with your controller (P1) and add a CPU, then the "
                               "stage (the host's pick counts). The match then runs online: you play your own port.");
        }
        if (!message.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, messageError ? ImVec4(1, 0.55f, 0.48f, 1) : ImVec4(0.7f, 0.74f, 0.82f, 1));
            ImGui::TextWrapped("%s", message.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::End();
        return open;
    }
} online;
#endif
