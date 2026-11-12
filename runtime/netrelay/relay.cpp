// pm_net: online relay helper (docs/design_online.md, phase 3). The game keeps its TCP transport
// (src/net/transport.cpp) and talks to this process on 127.0.0.1; this process carries the byte stream to
// the other PC. Steam never loads into the game: SteamAPI as app 480 hides the controllers from the
// process that initialises it (measured in the TTT2 port), so Steam lives here, in a leaf process that
// starts nothing.
//
//   pm_net <game side> <peer side>
//   game side:  --game-listen <port>     the game connects here (its PM_NET=join, PM_NET_ADDR=127.0.0.1:<port>)
//               --game-connect <port>    we connect to the game's listen port (PM_NET=host), retrying
//   peer side:  --peer-steam <steamid>   SteamNetworkingMessages to that user (Valve relays)
//               --peer-steam-any         Steam, the first user who sends to us (the host side)
//               --peer-listen <port> / --peer-connect <port>   plain TCP (tests: two relays on one PC)
//
// The relay is a byte pipe: TCP reads go out as reliable messages of at most 64 KB on channel 0 (ordered),
// and arrive as writes to the game socket, so the game's {size, type, payload} frames pass unchanged and a
// 10 MB start-sync message is split for free. Exits when the game socket closes.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef PM_HAVE_STEAM
#include "steam/steam_api.h"
#include "steam/isteamnetworkingmessages.h"
#include "steam/isteamnetworkingutils.h"
#endif

namespace
{
constexpr size_t kChunk = 64 * 1024;

SOCKET g_game = INVALID_SOCKET;
SOCKET g_peer = INVALID_SOCKET; // TCP peer mode only
std::atomic<bool> g_done{ false };
std::mutex g_pendingLock;
std::deque<std::vector<uint8_t>> g_toGame; // peer data that arrived before the game connected

void Log(const char* fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    std::fprintf(stderr, "[pm_net] ");
    std::vfprintf(stderr, fmt, a);
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
    va_end(a);
}

bool SendAll(SOCKET s, const uint8_t* p, size_t n)
{
    while (n)
    {
        const int k = send(s, reinterpret_cast<const char*>(p), int(n > kChunk ? kChunk : n), 0);
        if (k <= 0)
            return false;
        p += k;
        n -= size_t(k);
    }
    return true;
}

void NoDelay(SOCKET s)
{
    BOOL on = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
}

SOCKET ListenOne(uint16_t port)
{
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOL on = TRUE;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(l, 1) != 0)
    {
        Log("cannot listen on 127.0.0.1:%u", port);
        closesocket(l);
        return INVALID_SOCKET;
    }
    Log("listening on 127.0.0.1:%u", port);
    SOCKET s = accept(l, nullptr, nullptr);
    closesocket(l);
    if (s != INVALID_SOCKET)
        NoDelay(s);
    return s;
}

// Retries until it connects (the host game opens its port only when its session starts).
SOCKET ConnectRetry(uint16_t port)
{
    for (;;)
    {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0)
        {
            NoDelay(s);
            return s;
        }
        closesocket(s);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

// Peer data -> game (buffered until the game socket exists).
void ToGame(const uint8_t* p, size_t n)
{
    std::lock_guard l(g_pendingLock);
    if (g_game == INVALID_SOCKET)
    {
        g_toGame.emplace_back(p, p + n);
        return;
    }
    if (!SendAll(g_game, p, n))
        g_done = true;
}

void GameConnected(SOCKET s)
{
    std::lock_guard l(g_pendingLock);
    g_game = s;
    for (auto& b : g_toGame)
        SendAll(g_game, b.data(), b.size());
    g_toGame.clear();
    Log("game connected");
}

#ifdef PM_HAVE_STEAM
CSteamID g_steamPeer;
std::atomic<bool> g_anyPeer{ false };
std::mutex g_steamLock; // SteamNetworkingMessages calls from two threads

struct Callbacks
{
    STEAM_CALLBACK(Callbacks, OnSessionRequest, SteamNetworkingMessagesSessionRequest_t);
    STEAM_CALLBACK(Callbacks, OnSessionFailed, SteamNetworkingMessagesSessionFailed_t);
};

void Callbacks::OnSessionRequest(SteamNetworkingMessagesSessionRequest_t* r)
{
    const CSteamID who = r->m_identityRemote.GetSteamID();
    if (g_anyPeer && !g_steamPeer.IsValid())
        g_steamPeer = who;
    if (who == g_steamPeer)
    {
        SteamNetworkingMessages()->AcceptSessionWithUser(r->m_identityRemote);
        Log("peer %llu connected", (unsigned long long)who.ConvertToUint64());
    }
    else
        Log("ignored session request from %llu", (unsigned long long)who.ConvertToUint64());
}

void Callbacks::OnSessionFailed(SteamNetworkingMessagesSessionFailed_t* f)
{
    Log("session failed: %d %s", f->m_info.m_eEndReason, f->m_info.m_szEndDebug);
}

bool SteamStart()
{
    if (!LoadLibraryW(L"steam_api64.dll"))
    {
        Log("steam_api64.dll not found");
        return false;
    }
    SetEnvironmentVariableW(L"SteamAppId", L"480");
    SetEnvironmentVariableW(L"SteamGameId", L"480");
    SteamErrMsg err{};
    if (SteamAPI_InitEx(&err) != k_ESteamAPIInitResult_OK)
    {
        Log("Steam not available: %s", err);
        return false;
    }
    SteamNetworkingUtils()->InitRelayNetworkAccess();
    // Relay only (TTT2: ICE gathering can trip a fatal Steam assertion with some direct-connection settings).
    SteamNetworkingUtils()->SetGlobalConfigValueInt32(k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable,
                                                      k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_Disable);
    // The start sync is several MB at once: the default send rate (256 KB/s) would take ~40 s.
    SteamNetworkingUtils()->SetGlobalConfigValueInt32(k_ESteamNetworkingConfig_SendRateMin, 1024 * 1024);
    SteamNetworkingUtils()->SetGlobalConfigValueInt32(k_ESteamNetworkingConfig_SendRateMax, 8 * 1024 * 1024);
    Log("Steam running as %s (%llu)", SteamFriends()->GetPersonaName(),
        (unsigned long long)SteamUser()->GetSteamID().ConvertToUint64());
    return true;
}

bool SteamSend(const uint8_t* p, size_t n)
{
    std::lock_guard l(g_steamLock);
    if (!g_steamPeer.IsValid())
        return false;
    SteamNetworkingIdentity id;
    id.SetSteamID(g_steamPeer);
    for (;;)
    {
        const EResult r = SteamNetworkingMessages()->SendMessageToUser(id, p, uint32_t(n), k_nSteamNetworkingSend_Reliable, 0);
        if (r == k_EResultOK)
            return true;
        if (r != k_EResultLimitExceeded) // send queue full: wait for it to drain
        {
            Log("send failed: %d", int(r));
            return false;
        }
        g_steamLock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        g_steamLock.lock();
    }
}

void SteamPump()
{
    Callbacks cb;
    while (!g_done)
    {
        SteamAPI_RunCallbacks();
        SteamNetworkingMessage_t* msgs[32];
        int n;
        {
            std::lock_guard l(g_steamLock);
            n = SteamNetworkingMessages()->ReceiveMessagesOnChannel(0, msgs, 32);
        }
        for (int k = 0; k < n; ++k)
        {
            if (msgs[k]->m_identityPeer.GetSteamID() == g_steamPeer)
                ToGame(static_cast<const uint8_t*>(msgs[k]->m_pData), size_t(msgs[k]->m_cbSize));
            msgs[k]->Release();
        }
        if (n == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
#endif

// Game socket <-> peer until the game closes; then the process ends.
[[noreturn]] void GameLoop(int gameListen, int gameConnect, bool steam)
{
    SOCKET game = gameListen ? ListenOne(uint16_t(gameListen)) : ConnectRetry(uint16_t(gameConnect));
    if (game == INVALID_SOCKET)
        std::_Exit(3);
    GameConnected(game);
    std::vector<uint8_t> buf(kChunk);
    uint64_t sent = 0;
    while (!g_done)
    {
        const int k = recv(game, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0);
        if (k <= 0)
            break;
        bool ok;
#ifdef PM_HAVE_STEAM
        if (steam)
        {
            // The host side learns its peer from the first session request: hold game data until then.
            while (!g_steamPeer.IsValid() && !g_done)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            ok = SteamSend(buf.data(), size_t(k));
        }
        else
#endif
            ok = SendAll(g_peer, buf.data(), size_t(k));
        if (!ok)
            break;
        sent += uint64_t(k);
    }
    Log("game closed (%llu bytes sent)", (unsigned long long)sent);
    g_done = true;
    if (g_peer != INVALID_SOCKET)
        shutdown(g_peer, SD_BOTH);
    std::_Exit(0); // the peer thread may sit in recv / Steam
}

#ifdef PM_HAVE_STEAM
// --control <port>: lobbies for the launcher (its Online tab), one text line per command/event on a TCP
// socket to 127.0.0.1:<port> (not stdout: Steam's libraries print there). Lobby data "pm" = the launcher's
// tag (game id + build hash), so only matching builds see each other.
//   launcher -> pm_net: HOST <tag> | LIST <tag> | JOIN <lobby> | START | LEAVE
//   pm_net -> launcher: ME <steamid> <name> | HOSTED <lobby> | LOBBY <lobby> <members> <owner name> | LIST_END |
//                       JOINED <lobby> <owner> | JOIN_FAILED | PEER <steamid> <name> | PEER_LEFT <steamid> |
//                       INVITE <lobby> (a friend's Join Game) | GO host|join <peer> (start the game now) | ERROR <text>
// After GO the relay runs here (host: --game-connect 28100, join: --game-listen 28100) until the game closes.
SOCKET g_ctl = INVALID_SOCKET;
std::mutex g_ctlLock;
CSteamID g_lobby;
bool g_hosting = false;
std::string g_tag;

void Emit(const std::string& line)
{
    std::lock_guard l(g_ctlLock);
    const std::string s = line + "\n";
    SendAll(g_ctl, reinterpret_cast<const uint8_t*>(s.data()), s.size());
    Log("-> %s", line.c_str());
}

void Go(bool host, CSteamID peer)
{
    g_steamPeer = peer;
    Emit(std::string("GO ") + (host ? "host " : "join ") + std::to_string(peer.ConvertToUint64()));
    std::thread([host] { GameLoop(host ? 0 : 28100, host ? 28100 : 0, true); }).detach();
}

struct Lobbies
{
    CCallResult<Lobbies, LobbyCreated_t> created;
    CCallResult<Lobbies, LobbyMatchList_t> listed;
    STEAM_CALLBACK(Lobbies, OnEnter, LobbyEnter_t);
    STEAM_CALLBACK(Lobbies, OnChat, LobbyChatUpdate_t);
    STEAM_CALLBACK(Lobbies, OnData, LobbyDataUpdate_t);
    STEAM_CALLBACK(Lobbies, OnInvite, GameLobbyJoinRequested_t);
    void OnCreated(LobbyCreated_t* r, bool ioFail)
    {
        if (ioFail || r->m_eResult != k_EResultOK)
            return Emit("ERROR lobby not created");
        g_lobby = CSteamID(r->m_ulSteamIDLobby);
        g_hosting = true;
        SteamMatchmaking()->SetLobbyData(g_lobby, "pm", g_tag.c_str());
        SteamMatchmaking()->SetLobbyData(g_lobby, "name", SteamFriends()->GetPersonaName());
        Emit("HOSTED " + std::to_string(g_lobby.ConvertToUint64()));
    }
    void OnListed(LobbyMatchList_t* r, bool ioFail)
    {
        for (uint32 i = 0; !ioFail && i < r->m_nLobbiesMatching; ++i)
        {
            const CSteamID id = SteamMatchmaking()->GetLobbyByIndex(int(i));
            Emit("LOBBY " + std::to_string(id.ConvertToUint64()) + " " + std::to_string(SteamMatchmaking()->GetNumLobbyMembers(id)) +
                 " " + SteamMatchmaking()->GetLobbyData(id, "name"));
        }
        Emit("LIST_END");
    }
};
Lobbies* g_lobbies = nullptr;

void Lobbies::OnEnter(LobbyEnter_t* e)
{
    if (g_hosting)
        return; // our own lobby (HOSTED already sent)
    if (e->m_EChatRoomEnterResponse != k_EChatRoomEnterResponseSuccess)
        return Emit("JOIN_FAILED");
    g_lobby = CSteamID(e->m_ulSteamIDLobby);
    Emit("JOINED " + std::to_string(g_lobby.ConvertToUint64()) + " " +
         std::to_string(SteamMatchmaking()->GetLobbyOwner(g_lobby).ConvertToUint64()));
}

void Lobbies::OnChat(LobbyChatUpdate_t* c)
{
    if (CSteamID(c->m_ulSteamIDLobby) != g_lobby || CSteamID(c->m_ulSteamIDUserChanged) == SteamUser()->GetSteamID())
        return;
    const CSteamID who(c->m_ulSteamIDUserChanged);
    if (c->m_rgfChatMemberStateChange & k_EChatMemberStateChangeEntered)
        Emit("PEER " + std::to_string(who.ConvertToUint64()) + " " + SteamFriends()->GetFriendPersonaName(who));
    else
        Emit("PEER_LEFT " + std::to_string(who.ConvertToUint64()));
}

void Lobbies::OnData(LobbyDataUpdate_t* d)
{
    // The joiner: the host set "start" (its SteamID) -> start our game.
    if (g_hosting || CSteamID(d->m_ulSteamIDLobby) != g_lobby || d->m_ulSteamIDMember != d->m_ulSteamIDLobby || g_steamPeer.IsValid())
        return;
    if (const char* s = SteamMatchmaking()->GetLobbyData(g_lobby, "start"); s && *s)
        Go(false, CSteamID(uint64(std::strtoull(s, nullptr, 10))));
}

void Lobbies::OnInvite(GameLobbyJoinRequested_t* j)
{
    Emit("INVITE " + std::to_string(j->m_steamIDLobby.ConvertToUint64()));
}

void Command(const std::string& line)
{
    std::lock_guard l(g_steamLock);
    const size_t sp = line.find(' ');
    const std::string cmd = line.substr(0, sp), arg = sp == std::string::npos ? "" : line.substr(sp + 1);
    if (cmd == "HOST")
    {
        g_tag = arg;
        g_lobbies->created.Set(SteamMatchmaking()->CreateLobby(k_ELobbyTypePublic, 2), g_lobbies, &Lobbies::OnCreated);
    }
    else if (cmd == "LIST")
    {
        SteamMatchmaking()->AddRequestLobbyListStringFilter("pm", arg.c_str(), k_ELobbyComparisonEqual);
        SteamMatchmaking()->AddRequestLobbyListDistanceFilter(k_ELobbyDistanceFilterWorldwide);
        g_lobbies->listed.Set(SteamMatchmaking()->RequestLobbyList(), g_lobbies, &Lobbies::OnListed);
    }
    else if (cmd == "JOIN")
        SteamMatchmaking()->JoinLobby(CSteamID(uint64(std::strtoull(arg.c_str(), nullptr, 10))));
    else if (cmd == "START" && g_hosting)
    {
        for (int i = 0; i < SteamMatchmaking()->GetNumLobbyMembers(g_lobby); ++i)
            if (const CSteamID m = SteamMatchmaking()->GetLobbyMemberByIndex(g_lobby, i); m != SteamUser()->GetSteamID())
            {
                SteamMatchmaking()->SetLobbyData(g_lobby, "start", std::to_string(SteamUser()->GetSteamID().ConvertToUint64()).c_str());
                SteamMatchmaking()->SetLobbyJoinable(g_lobby, false);
                Go(true, m);
                return;
            }
        Emit("ERROR nobody joined yet");
    }
    else if (cmd == "LEAVE" && g_lobby.IsValid())
    {
        SteamMatchmaking()->LeaveLobby(g_lobby);
        g_lobby = CSteamID();
        g_hosting = false;
    }
}

int Control(uint16_t port)
{
    g_ctl = ConnectRetry(port);
    if (!SteamStart())
    {
        Emit("ERROR Steam not available");
        return 3;
    }
    {
        std::lock_guard l(g_steamLock);
        g_lobbies = new Lobbies;
    }
    Emit("ME " + std::to_string(SteamUser()->GetSteamID().ConvertToUint64()) + " " + SteamFriends()->GetPersonaName());
    std::thread(SteamPump).detach();
    std::string line;
    char c;
    while (recv(g_ctl, &c, 1, 0) == 1)
    {
        if (c == '\r')
            continue;
        if (c != '\n')
        {
            line += c;
            continue;
        }
        Log("<- %s", line.c_str());
        Command(line);
        line.clear();
    }
    Log("launcher closed");
    if (g_lobby.IsValid())
        SteamMatchmaking()->LeaveLobby(g_lobby);
    if (g_steamPeer.IsValid())
        for (;;) // a game relay runs: it ends the process when the game closes
            std::this_thread::sleep_for(std::chrono::seconds(1));
    return 0;
}
#endif
} // namespace

int main(int argc, char** argv)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    int gameListen = 0, gameConnect = 0, peerListen = 0, peerConnect = 0, control = 0;
    unsigned long long steamPeer = 0;
    bool steamAny = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : "0";
        if (a == "--game-listen") gameListen = std::atoi(v), ++i;
        else if (a == "--game-connect") gameConnect = std::atoi(v), ++i;
        else if (a == "--peer-listen") peerListen = std::atoi(v), ++i;
        else if (a == "--peer-connect") peerConnect = std::atoi(v), ++i;
        else if (a == "--peer-steam") steamPeer = std::strtoull(v, nullptr, 10), ++i;
        else if (a == "--peer-steam-any") steamAny = true;
        else if (a == "--control") control = std::atoi(v), ++i;
    }
    if (control)
    {
#ifdef PM_HAVE_STEAM
        return Control(uint16_t(control));
#else
        Log("built without the Steamworks SDK");
        return 3;
#endif
    }
    if (!(gameListen || gameConnect) || !(peerListen || peerConnect || steamPeer || steamAny))
    {
        std::fprintf(stderr, "usage: pm_net --game-listen|--game-connect <port> --peer-listen|--peer-connect <port> | --peer-steam <id> | --peer-steam-any\n"
                             "       pm_net --control <port>   (lobbies for the launcher)\n");
        return 2;
    }

    // Peer link first (data from the peer is buffered until the game connects).
    const bool steam = steamPeer || steamAny;
    if (steam)
    {
#ifdef PM_HAVE_STEAM
        if (!SteamStart())
            return 3;
        g_anyPeer = steamAny;
        if (steamPeer)
            g_steamPeer = CSteamID(uint64(steamPeer));
        std::thread(SteamPump).detach();
#else
        Log("built without the Steamworks SDK");
        return 3;
#endif
    }
    else
    {
        g_peer = peerListen ? ListenOne(uint16_t(peerListen)) : ConnectRetry(uint16_t(peerConnect));
        if (g_peer == INVALID_SOCKET)
            return 3;
        Log("peer connected (tcp)");
        std::thread([] {
            std::vector<uint8_t> buf(kChunk);
            for (;;)
            {
                const int k = recv(g_peer, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0);
                if (k <= 0)
                    break;
                ToGame(buf.data(), size_t(k));
            }
            Log("peer closed");
            g_done = true;
            if (g_game != INVALID_SOCKET)
                shutdown(g_game, SD_BOTH);
        }).detach();
    }
    GameLoop(gameListen, gameConnect, steam);
}
