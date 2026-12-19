// pm_net: online relay helper (docs/design_online.md, phase 3). The game keeps its TCP transport
// (src/net/transport.cpp) and talks to this process on 127.0.0.1; this process carries the byte stream to
// the other PC. Steam never loads into the game: SteamAPI as app 480 hides the controllers from the
// process that initialises it (measured in the TTT2 port), so Steam lives here, in a leaf process that
// starts nothing.
//
//   pm_net --direct-control|--direct-host|--direct-join ...   play without Steam (join codes, addresses): direct.inl
//   pm_net <game side> <peer side>
//   game side:  --game-listen <port>     the game connects here (its PM_NET=join, PM_NET_ADDR=127.0.0.1:<port>)
//               --game-connect <port>    we connect to the game's listen port (PM_NET=host), retrying
//   peer side:  --peer-steam <steamid>   SteamNetworkingMessages to that user (Valve relays)
//               --peer-steam-any         Steam, the first user who sends to us (the host side)
//               --peer-listen <port> / --peer-connect <port>   plain TCP (tests: two relays on one PC)
//   spectators: --spectate               this relay carries a spectator's game (Steam channel 1 to the host)
//               --spec-game <port>       host: fan spectators out to the game's spectator port (28110): every
//                                        Steam user sending on channel 1 gets its own game connection
//               --spec-listen <port>     host: also TCP spectators (tests; each accepted socket = one spectator,
//                                        its game connection opens on its first data, as for Steam users)
//   3-4 players: the first joiner is the peer above; on the host, every further player (Steam: a member named in
//               lobby data "player", on channel 0; tests: --player-listen <port>, one TCP socket each) gets its own
//               connection to the game's player port, like a spectator to the spectator port.
//
// The relay is a byte pipe: TCP reads go out as reliable messages of at most 64 KB on channel 0 (ordered),
// and arrive as writes to the game socket, so the game's {size, type, payload} frames pass unchanged and a
// 10 MB start-sync message is split for free. Exits when the game socket closes.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else // POSIX sockets under the winsock names used below
#include <arpa/inet.h>
#include <csignal>
#include <execinfo.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
using SOCKET = int;
using BOOL = int;
constexpr int INVALID_SOCKET = -1;
constexpr int TRUE = 1;
#define SD_BOTH SHUT_RDWR
inline int closesocket(int s) { return close(s); }
#endif
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "log_privacy.h"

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
int g_channel = 0;                          // Steam channel of the game stream: 0 player, 1 spectator (--spectate)
int g_specGamePort = 0;                     // host: the game's spectator port (--spec-game), 0 = no spectators

void Log(const char* fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    char buf[2048];
    std::vsnprintf(buf, sizeof buf, fmt, a);
    va_end(a);
    const std::string line = logprivacy::Scrub(buf); // logs get shared: no Steam names or full IDs
    if (line.empty() && buf[0])
        return;
    std::fprintf(stderr, "[pm_net] %s\n", line.c_str());
    std::fflush(stderr);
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

SOCKET ListenSocket(uint16_t port, int backlog)
{
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOL on = TRUE;
#ifdef _WIN32
    // Windows lets a second listener bind a port that is in use (with SO_REUSEADDR, and by default when one side
    // is 127.0.0.1 and the other 0.0.0.0): a helper left over from an earlier game then took the connection meant
    // for the new game, which waited for its peer forever. Exclusive: the second bind fails and says so.
    setsockopt(l, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof(on));
#else
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
#endif
    if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(l, backlog) != 0)
    {
        Log("cannot listen on 127.0.0.1:%u", port);
        closesocket(l);
        return INVALID_SOCKET;
    }
    Log("listening on 127.0.0.1:%u", port);
    return l;
}

SOCKET ListenOne(uint16_t port)
{
    SOCKET l = ListenSocket(port, 1);
    if (l == INVALID_SOCKET)
        return INVALID_SOCKET;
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

// Host side: one spectator = a connection to the game's spectator port <-> a remote (TCP socket or Steam user on
// channel 1). Remote data is buffered until the game connection exists.
struct SpecLink
{
    SOCKET game = INVALID_SOCKET, tcp = INVALID_SOCKET;
    uint64_t steam = 0;
    uint16_t gamePort = 0; // the game's spectator port, or its player port for players 3-4
    int channel = 1;       // Steam channel: 1 spectator, 0 player
    std::mutex lock;
    std::deque<std::vector<uint8_t>> pending;
    std::atomic<bool> dead{ false };
};
bool SteamSendTo(uint64_t user, int channel, const uint8_t* p, size_t n);

void SpecToGame(SpecLink& l, const uint8_t* p, size_t n)
{
    std::lock_guard g(l.lock);
    if (l.game == INVALID_SOCKET)
        l.pending.emplace_back(p, p + n);
    else if (!SendAll(l.game, p, n))
        l.dead = true;
}

// Game -> remote until either side closes.
void SpecRun(std::shared_ptr<SpecLink> l)
{
    // Players 3-4 connect after P2 (the main game connection) and one at a time: the game numbers its players
    // by connection order.
    static std::mutex playerOrder;
    std::unique_lock<std::mutex> order(playerOrder, std::defer_lock);
    if (l->channel == 0)
    {
        while (g_game == INVALID_SOCKET && !g_done)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        order.lock();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    SOCKET game = ConnectRetry(l->gamePort ? l->gamePort : uint16_t(g_specGamePort));
    {
        std::lock_guard g(l->lock);
        l->game = game;
        for (auto& b : l->pending)
            SendAll(game, b.data(), b.size());
        l->pending.clear();
    }
    if (order.owns_lock())
        order.unlock();
    const char* what = l->channel == 0 ? "player" : "spectator";
    Log("%s %llu: game connected", what, (unsigned long long)(l->steam ? l->steam : uint64_t(l->tcp)));
    std::vector<uint8_t> buf(kChunk);
    while (!l->dead)
    {
        const int k = recv(game, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0);
        if (k <= 0)
            break;
        const bool ok = l->tcp != INVALID_SOCKET ? SendAll(l->tcp, buf.data(), size_t(k)) : SteamSendTo(l->steam, l->channel, buf.data(), size_t(k));
        if (!ok)
            break;
    }
    l->dead = true;
    shutdown(game, SD_BOTH);
    if (l->tcp != INVALID_SOCKET)
        shutdown(l->tcp, SD_BOTH);
    Log("%s %llu: closed", what, (unsigned long long)(l->steam ? l->steam : uint64_t(l->tcp)));
}

// --spec-listen: TCP spectators (tests); --player-listen: TCP players 3-4 (gamePort = the game's player port).
void SpecAcceptTcp(uint16_t port, uint16_t gamePort, int channel)
{
    SOCKET ls = ListenSocket(port, 8);
    if (ls == INVALID_SOCKET)
        return;
    for (;;)
    {
        SOCKET s = accept(ls, nullptr, nullptr);
        if (s == INVALID_SOCKET)
            return;
        NoDelay(s);
        auto l = std::make_shared<SpecLink>();
        l->tcp = s;
        l->gamePort = gamePort;
        l->channel = channel;
        if (channel == 0)
            std::thread(SpecRun, l).detach(); // a player sends nothing before the game does: connect now
        std::thread([l] {
            std::vector<uint8_t> buf(kChunk);
            for (bool first = true;; first = false)
            {
                const int k = recv(l->tcp, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0);
                if (k <= 0)
                    break;
                if (first && l->channel != 0)
                    std::thread(SpecRun, l).detach(); // like a Steam spectator: known from its first message
                SpecToGame(*l, buf.data(), size_t(k));
            }
            l->dead = true;
            std::lock_guard g(l->lock);
            if (l->game != INVALID_SOCKET)
                shutdown(l->game, SD_BOTH);
        }).detach();
    }
}

#ifdef PM_HAVE_STEAM
CSteamID g_steamPeer;
std::atomic<bool> g_anyPeer{ false };
std::mutex g_steamLock; // SteamNetworkingMessages calls from two threads
std::map<uint64_t, std::shared_ptr<SpecLink>> g_specSteam; // host: spectators by SteamID (pump thread only)
std::map<uint64_t, std::shared_ptr<SpecLink>> g_extraSteam; // host: players 3-4 by SteamID (pump thread only)
std::vector<uint64_t> g_extraPlayers;                       // host: players 3-4 (set at START)
int g_gamePlayerPort = 28100;                               // host: the game's player port
CSteamID g_lobby;                                          // control mode: our lobby
bool InLobby(const CSteamID& who)
{
    if (!g_lobby.IsValid())
        return true; // no lobby (command-line relay): any user
    for (int i = 0; i < SteamMatchmaking()->GetNumLobbyMembers(g_lobby); ++i)
        if (SteamMatchmaking()->GetLobbyMemberByIndex(g_lobby, i) == who)
            return true;
    return false;
}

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
    const bool extra = std::find(g_extraPlayers.begin(), g_extraPlayers.end(), who.ConvertToUint64()) != g_extraPlayers.end();
    if (who == g_steamPeer || extra || (g_specGamePort && InLobby(who)))
    {
        SteamNetworkingMessages()->AcceptSessionWithUser(r->m_identityRemote);
        Log("%s %llu connected", who == g_steamPeer || extra ? "player" : "spectator", (unsigned long long)who.ConvertToUint64());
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
#ifdef _WIN32
    if (!LoadLibraryW(L"steam_api64.dll"))
    {
        Log("steam_api64.dll not found");
        return false;
    }
    SetEnvironmentVariableW(L"SteamAppId", L"480");
    SetEnvironmentVariableW(L"SteamGameId", L"480");
#else // libsteam_api.so is linked (rpath $ORIGIN, copied next to pm_net)
    setenv("SteamAppId", "480", 1);
    setenv("SteamGameId", "480", 1);
#endif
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

bool SteamSendTo(uint64_t user, int channel, const uint8_t* p, size_t n)
{
    std::lock_guard l(g_steamLock);
    if (!user)
        return false;
    SteamNetworkingIdentity id;
    id.SetSteamID(CSteamID(uint64(user)));
    for (;;)
    {
        const EResult r = SteamNetworkingMessages()->SendMessageToUser(id, p, uint32_t(n), k_nSteamNetworkingSend_Reliable, channel);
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

bool SteamSend(const uint8_t* p, size_t n)
{
    return g_steamPeer.IsValid() && SteamSendTo(g_steamPeer.ConvertToUint64(), g_channel, p, n);
}

void SteamPump()
{
    Callbacks cb;
    while (!g_done)
    {
        {
            // Lobby callbacks make Steam calls; the control thread's commands (Command) must not run at the same
            // time (two pm_net instances on one account crashed 0xC0000005 in the room test without this).
            std::lock_guard l(g_steamLock);
            SteamAPI_RunCallbacks();
        }
        SteamNetworkingMessage_t* msgs[32];
        int n, ns = 0;
        {
            std::lock_guard l(g_steamLock);
            n = SteamNetworkingMessages()->ReceiveMessagesOnChannel(g_channel, msgs, 32);
        }
        for (int k = 0; k < n; ++k)
        {
            const uint64_t who = msgs[k]->m_identityPeer.GetSteamID().ConvertToUint64();
            if (msgs[k]->m_identityPeer.GetSteamID() == g_steamPeer)
                ToGame(static_cast<const uint8_t*>(msgs[k]->m_pData), size_t(msgs[k]->m_cbSize));
            else if (g_channel == 0 && std::find(g_extraPlayers.begin(), g_extraPlayers.end(), who) != g_extraPlayers.end())
            {
                // Host: players 3-4 (their game connections opened at START).
                if (auto it = g_extraSteam.find(who); it != g_extraSteam.end() && !it->second->dead)
                    SpecToGame(*it->second, static_cast<const uint8_t*>(msgs[k]->m_pData), size_t(msgs[k]->m_cbSize));
            }
            msgs[k]->Release();
        }
        // Host: spectators' streams (channel 1), one game connection each.
        if (g_specGamePort && g_channel == 0)
        {
            {
                std::lock_guard l(g_steamLock);
                ns = SteamNetworkingMessages()->ReceiveMessagesOnChannel(1, msgs, 32);
            }
            for (int k = 0; k < ns; ++k)
            {
                const uint64_t who = msgs[k]->m_identityPeer.GetSteamID().ConvertToUint64();
                auto& l = g_specSteam[who];
                if (!l || l->dead)
                {
                    l = std::make_shared<SpecLink>();
                    l->steam = who;
                    std::thread(SpecRun, l).detach();
                }
                SpecToGame(*l, static_cast<const uint8_t*>(msgs[k]->m_pData), size_t(msgs[k]->m_cbSize));
                msgs[k]->Release();
            }
        }
        if (n == 0 && ns == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
#else
bool SteamSendTo(uint64_t, int, const uint8_t*, size_t) { return false; }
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
//   launcher -> pm_net: TAG <tag> | HOST <tag> [pub|priv] | LIST <tag> | CODE <tag> <code> | JOIN <lobby> | WATCH <lobby> |
//                       START | LEAVE | KICK <steamid> | FRIENDS | INVITE_TO <steamid>
//   pm_net -> launcher: ME <steamid> <name> | HOSTED <lobby> [code] | LOBBY <lobby> <players> <started 0|1> <owner name> |
//                       LIST_END | JOINED <lobby> <owner> | JOIN_FAILED | CODE_NOT_FOUND | KICKED |
//                       PEER <steamid> <name> | PEER_LEFT <steamid> | WATCHER <steamid> <name> | WATCHER_LEFT <steamid> |
//                       ROOM <pub|priv> <code|-> then MEMBER <steamid> <slot 1|2|0=watch> <name> lines and ROOM_END |
//                       FRIEND <steamid> <in Project Nexus 0|1> <name> lines and FRIENDS_END |
//                       INVITE <lobby> (a friend's Join Game) | GO host|join|spectate <peer> (start the game now) | ERROR <text>
// Rooms (docs/design_online.md "Rooms"): every lobby is k_ELobbyTypePublic (Steam never lists private lobbies, so a
// code could not find one); lobby data "vis" = pub (in the browser, LIST filters on it) or priv (only found by its
// "code"). The host owns the slots: lobby data "p2" = the member playing as P2 (first "play" member; later "play"
// members watch until P2 frees up). Kick: lobby data "kick" = member id; that member leaves on its own (Steam has
// no kick) and the host refuses it when it comes back. Joining checks lobby data "pm" against our tag (invites skip
// the list filter).
// After GO the relay runs here (host: --game-connect 28100 + spectators to 28110, join: --game-listen 28100,
// spectate: --game-listen 28110 on channel 1) until the game closes.
// Lobby: up to 10 members. Each member sets member data "role" = play|watch after entering; the host reports
// PEER/WATCHER on that, keeps lobby data "players" (host + role play) and starts with the first "play" member.
// The lobby stays joinable after START (lobby data "start" = host SteamID, "player" = the chosen joiner's):
// only that member goes GO join; every other member (watchers, late players, invites) goes GO spectate.
SOCKET g_ctl = INVALID_SOCKET;
std::mutex g_ctlLock;
bool g_hosting = false, g_watching = false;
std::map<uint64_t, std::string> g_roles; // host: member -> role it reported
std::string g_tag;
std::vector<uint64_t> g_kicked;          // host: members kicked from this room
void Emit(const std::string& line);

// Steam getters can return null (member or lobby already gone): never build a std::string from that.
inline std::string S(const char* p) { return p ? p : ""; }

uint64_t LobbyU64(const char* key)
{
    const char* v = SteamMatchmaking()->GetLobbyData(g_lobby, key);
    return v && *v ? std::strtoull(v, nullptr, 10) : 0;
}

// Room state to the launcher: visibility, code, every member with its slot (1 host, 2 P2, 0 watching).
void EmitRoom()
{
    if (!g_lobby.IsValid())
        return;
    const std::string vis = S(SteamMatchmaking()->GetLobbyData(g_lobby, "vis"));
    const std::string code = S(SteamMatchmaking()->GetLobbyData(g_lobby, "code"));
    Emit("ROOM " + (vis.empty() ? std::string("pub") : vis) + " " + (code.empty() ? std::string("-") : code));
    const CSteamID owner = SteamMatchmaking()->GetLobbyOwner(g_lobby);
    const uint64_t pk[3] = { LobbyU64("p2"), LobbyU64("p3"), LobbyU64("p4") };
    for (int i = 0; i < SteamMatchmaking()->GetNumLobbyMembers(g_lobby); ++i)
    {
        const CSteamID m = SteamMatchmaking()->GetLobbyMemberByIndex(g_lobby, i);
        if (!m.IsValid())
            continue;
        int slot = m == owner ? 1 : 0;
        for (int k = 0; k < 3; ++k)
            if (pk[k] && m.ConvertToUint64() == pk[k])
                slot = k + 2;
        Emit("MEMBER " + std::to_string(m.ConvertToUint64()) + " " + std::to_string(slot) + " " + S(SteamFriends()->GetFriendPersonaName(m)));
    }
    Emit("ROOM_END");
}

// Host: P2-P4 = members that reported role play, in arrival order; a slot is kept while its member stays and
// plays, and the rest move up when one leaves.
void AssignSlots()
{
    std::vector<uint64_t> keep;
    for (const char* key : { "p2", "p3", "p4" })
        if (const uint64_t p = LobbyU64(key); p && g_roles.count(p) && g_roles[p] == "play" && InLobby(CSteamID(uint64(p))))
            keep.push_back(p);
    for (int i = 0; i < SteamMatchmaking()->GetNumLobbyMembers(g_lobby) && keep.size() < 3; ++i)
        if (const CSteamID m = SteamMatchmaking()->GetLobbyMemberByIndex(g_lobby, i);
            m != SteamUser()->GetSteamID() && g_roles[m.ConvertToUint64()] == "play" &&
            std::find(keep.begin(), keep.end(), m.ConvertToUint64()) == keep.end())
            keep.push_back(m.ConvertToUint64());
    const char* keys[3] = { "p2", "p3", "p4" };
    for (size_t k = 0; k < 3; ++k)
        SteamMatchmaking()->SetLobbyData(g_lobby, keys[k], k < keep.size() ? std::to_string(keep[k]).c_str() : "");
}

// Host: the players besides the host, P2 first.
std::vector<uint64_t> SlotPlayers()
{
    std::vector<uint64_t> v;
    for (const char* key : { "p2", "p3", "p4" })
        if (const uint64_t p = LobbyU64(key))
            v.push_back(p);
    return v;
}

std::string NewCode() // 6 characters, no 0/O/1/I/L
{
    static const char kAlpha[] = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
    std::random_device rd;
    std::string c;
    for (int i = 0; i < 6; ++i)
        c += kAlpha[rd() % (sizeof(kAlpha) - 1)];
    return c;
}

std::string NormCode(const std::string& in) // what the player typed: uppercase, no dashes/spaces
{
    std::string c;
    for (char ch : in)
        if (std::isalnum((unsigned char)ch))
            c += char(std::toupper((unsigned char)ch));
    return c;
}

void Emit(const std::string& line)
{
    std::lock_guard l(g_ctlLock);
    const std::string s = line + "\n";
    SendAll(g_ctl, reinterpret_cast<const uint8_t*>(s.data()), s.size());
    Log("-> %s", line.c_str());
}

void Go(bool host, CSteamID peer, int players = 2)
{
    g_steamPeer = peer;
    if (host)
        g_specGamePort = 28110;
    if (g_watching)
        g_channel = 1;
    Emit(std::string("GO ") + (host ? "host " : g_watching ? "spectate " : "join ") + std::to_string(peer.ConvertToUint64()) +
         (host ? " " + std::to_string(players) : std::string()));
    const int listen = host ? 0 : g_watching ? 28110 : 28100;
    std::thread([host, listen] { GameLoop(listen, host ? 28100 : 0, true); }).detach();
}

// Host: lobby data "players" = host + members that reported role play.
void CountPlayers()
{
    AssignSlots();
    SteamMatchmaking()->SetLobbyData(g_lobby, "players", std::to_string(1 + SlotPlayers().size()).c_str());
}

struct Lobbies
{
    CCallResult<Lobbies, LobbyCreated_t> created;
    CCallResult<Lobbies, LobbyMatchList_t> listed, coded;
    std::string vis = "pub";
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
        g_roles.clear();
        SteamMatchmaking()->SetLobbyData(g_lobby, "players", "1");
        SteamMatchmaking()->SetLobbyData(g_lobby, "pm", g_tag.c_str());
        SteamMatchmaking()->SetLobbyData(g_lobby, "name", SteamFriends()->GetPersonaName());
        g_kicked.clear();
        const std::string code = vis == "priv" ? NewCode() : std::string();
        SteamMatchmaking()->SetLobbyData(g_lobby, "vis", vis.c_str());
        if (!code.empty())
            SteamMatchmaking()->SetLobbyData(g_lobby, "code", code.c_str());
        Emit("HOSTED " + std::to_string(g_lobby.ConvertToUint64()) + (code.empty() ? "" : " " + code));
        EmitRoom();
    }
    void OnCoded(LobbyMatchList_t* r, bool ioFail)
    {
        if (ioFail || !r->m_nLobbiesMatching)
            return Emit("CODE_NOT_FOUND");
        g_watching = false;
        SteamMatchmaking()->JoinLobby(SteamMatchmaking()->GetLobbyByIndex(0));
    }
    void OnListed(LobbyMatchList_t* r, bool ioFail)
    {
        for (uint32 i = 0; !ioFail && i < r->m_nLobbiesMatching; ++i)
        {
            const CSteamID id = SteamMatchmaking()->GetLobbyByIndex(int(i));
            const char* players = SteamMatchmaking()->GetLobbyData(id, "players");
            const char* start = SteamMatchmaking()->GetLobbyData(id, "start");
            Emit("LOBBY " + std::to_string(id.ConvertToUint64()) + " " + std::to_string(players && *players ? std::atoi(players) : 1) +
                 " " + (start && *start ? "1" : "0") + " " + S(SteamMatchmaking()->GetLobbyData(id, "name")));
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
    // Invites skip the list's tag filter: a room for another game or version would desync.
    if (const char* t = SteamMatchmaking()->GetLobbyData(g_lobby, "pm"); !g_tag.empty() && (!t || g_tag != t))
    {
        SteamMatchmaking()->LeaveLobby(g_lobby);
        g_lobby = CSteamID();
        return Emit("ERROR That room is for a different game or Project Nexus version.");
    }
    // A started lobby takes no more players: watch.
    if (const char* s = SteamMatchmaking()->GetLobbyData(g_lobby, "start"); s && *s)
        g_watching = true;
    SteamMatchmaking()->SetLobbyMemberData(g_lobby, "role", g_watching ? "watch" : "play");
    Emit("JOINED " + std::to_string(g_lobby.ConvertToUint64()) + " " +
         std::to_string(SteamMatchmaking()->GetLobbyOwner(g_lobby).ConvertToUint64()));
    // A watcher entering a lobby whose match already started: spectate now.
    EmitRoom();
    if (const char* s = SteamMatchmaking()->GetLobbyData(g_lobby, "start"); g_watching && s && *s && !g_steamPeer.IsValid())
        Go(false, CSteamID(uint64(std::strtoull(s, nullptr, 10))));
}

void Lobbies::OnChat(LobbyChatUpdate_t* c)
{
    if (CSteamID(c->m_ulSteamIDLobby) != g_lobby || CSteamID(c->m_ulSteamIDUserChanged) == SteamUser()->GetSteamID())
        return;
    const CSteamID who(c->m_ulSteamIDUserChanged);
    EmitRoom();
    // Entered: reported once the member's role arrives (OnData). Left: by the role it had.
    if (!(c->m_rgfChatMemberStateChange & k_EChatMemberStateChangeEntered) && g_hosting)
    {
        const auto it = g_roles.find(who.ConvertToUint64());
        const auto players = SlotPlayers();
        const bool watcher = std::find(players.begin(), players.end(), who.ConvertToUint64()) == players.end(); // a player left = PEER_LEFT
        if (it != g_roles.end())
            g_roles.erase(it);
        CountPlayers();
        EmitRoom();
        Emit(std::string(watcher ? "WATCHER_LEFT " : "PEER_LEFT ") + std::to_string(who.ConvertToUint64()));
    }
}

void Lobbies::OnData(LobbyDataUpdate_t* d)
{
    if (CSteamID(d->m_ulSteamIDLobby) != g_lobby)
        return;
    // Host: a member's role arrived (or changed).
    if (g_hosting && d->m_ulSteamIDMember != d->m_ulSteamIDLobby)
    {
        const CSteamID who(d->m_ulSteamIDMember);
        const std::string role = S(SteamMatchmaking()->GetLobbyMemberData(g_lobby, who, "role"));
        if (role.empty() || who == SteamUser()->GetSteamID() || g_roles[who.ConvertToUint64()] == role)
            return;
        if (std::find(g_kicked.begin(), g_kicked.end(), who.ConvertToUint64()) != g_kicked.end())
        {
            SteamMatchmaking()->SetLobbyData(g_lobby, "kick", std::to_string(who.ConvertToUint64()).c_str());
            return;
        }
        g_roles[who.ConvertToUint64()] = role;
        CountPlayers();
        const auto players = SlotPlayers();
        const bool p2 = std::find(players.begin(), players.end(), who.ConvertToUint64()) != players.end();
        Emit(std::string(p2 ? "PEER " : "WATCHER ") + std::to_string(who.ConvertToUint64()) + " " + S(SteamFriends()->GetFriendPersonaName(who)));
        EmitRoom();
        return;
    }
    if (g_hosting)
        return EmitRoom();
    // Kicked by the host: leave.
    if (LobbyU64("kick") == SteamUser()->GetSteamID().ConvertToUint64() && !g_steamPeer.IsValid())
    {
        SteamMatchmaking()->LeaveLobby(g_lobby);
        g_lobby = CSteamID();
        g_watching = false;
        return Emit("KICKED");
    }
    EmitRoom();
    // The joiner or a watcher: the host set "start" (its SteamID) -> start our game. Only the member named in
    // "player" plays; anyone else spectates.
    if (g_hosting || d->m_ulSteamIDMember != d->m_ulSteamIDLobby || g_steamPeer.IsValid())
        return;
    // "player": the playing members' ids, comma-separated (P2 first).
    if (const char* p = SteamMatchmaking()->GetLobbyData(g_lobby, "player");
        p && *p && ("," + std::string(p) + ",").find("," + std::to_string(SteamUser()->GetSteamID().ConvertToUint64()) + ",") == std::string::npos)
        g_watching = true;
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
    if (cmd == "TAG")
        g_tag = arg;
    else if (cmd == "HOST")
    {
        const size_t v = arg.find(' ');
        g_tag = arg.substr(0, v);
        g_lobbies->vis = v != std::string::npos && arg.substr(v + 1) == "priv" ? "priv" : "pub";
        g_lobbies->created.Set(SteamMatchmaking()->CreateLobby(k_ELobbyTypePublic, 10), g_lobbies, &Lobbies::OnCreated);
    }
    else if (cmd == "LIST")
    {
        SteamMatchmaking()->AddRequestLobbyListStringFilter("pm", arg.c_str(), k_ELobbyComparisonEqual);
        SteamMatchmaking()->AddRequestLobbyListStringFilter("vis", "pub", k_ELobbyComparisonEqual);
        SteamMatchmaking()->AddRequestLobbyListDistanceFilter(k_ELobbyDistanceFilterWorldwide);
        g_lobbies->listed.Set(SteamMatchmaking()->RequestLobbyList(), g_lobbies, &Lobbies::OnListed);
    }
    else if (cmd == "CODE")
    {
        const size_t v = arg.find(' ');
        g_tag = arg.substr(0, v);
        const std::string code = NormCode(v == std::string::npos ? "" : arg.substr(v + 1));
        SteamMatchmaking()->AddRequestLobbyListStringFilter("pm", g_tag.c_str(), k_ELobbyComparisonEqual);
        SteamMatchmaking()->AddRequestLobbyListStringFilter("code", code.c_str(), k_ELobbyComparisonEqual);
        SteamMatchmaking()->AddRequestLobbyListDistanceFilter(k_ELobbyDistanceFilterWorldwide);
        SteamMatchmaking()->AddRequestLobbyListResultCountFilter(1);
        g_lobbies->coded.Set(SteamMatchmaking()->RequestLobbyList(), g_lobbies, &Lobbies::OnCoded);
    }
    else if (cmd == "KICK" && g_hosting && g_lobby.IsValid())
    {
        const uint64_t who = std::strtoull(arg.c_str(), nullptr, 10);
        g_kicked.push_back(who);
        g_roles.erase(who);
        SteamMatchmaking()->SetLobbyData(g_lobby, "kick", arg.c_str());
        CountPlayers();
        EmitRoom();
    }
    else if (cmd == "FRIENDS")
    {
        const int n = SteamFriends()->GetFriendCount(k_EFriendFlagImmediate);
        for (int i = 0; i < n; ++i)
        {
            const CSteamID id = SteamFriends()->GetFriendByIndex(i, k_EFriendFlagImmediate);
            if (SteamFriends()->GetFriendPersonaState(id) == k_EPersonaStateOffline)
                continue;
            FriendGameInfo_t game{};
            const bool inApp = SteamFriends()->GetFriendGamePlayed(id, &game) && game.m_gameID.AppID() == SteamUtils()->GetAppID();
            Emit("FRIEND " + std::to_string(id.ConvertToUint64()) + " " + (inApp ? "1 " : "0 ") + S(SteamFriends()->GetFriendPersonaName(id)));
        }
        Emit("FRIENDS_END");
    }
    else if (cmd == "INVITE_TO" && g_lobby.IsValid())
    {
        if (!SteamMatchmaking()->InviteUserToLobby(g_lobby, CSteamID(uint64(std::strtoull(arg.c_str(), nullptr, 10)))))
            Emit("ERROR Steam did not send the invite.");
    }
    else if (cmd == "JOIN" || cmd == "WATCH")
    {
        g_watching = cmd == "WATCH";
        SteamMatchmaking()->JoinLobby(CSteamID(uint64(std::strtoull(arg.c_str(), nullptr, 10))));
    }
    else if (cmd == "START" && g_hosting)
    {
        AssignSlots();
        if (const auto players = SlotPlayers(); !players.empty())
        {
            const CSteamID m{ uint64(players[0]) };
            std::string list;
            for (uint64_t p : players)
                list += (list.empty() ? "" : ",") + std::to_string(p);
            // Players 3-4: a game connection each now (the game waits for every player before it starts).
            for (size_t k = 1; k < players.size(); ++k)
            {
                auto l = std::make_shared<SpecLink>();
                l->steam = players[k];
                l->gamePort = uint16_t(g_gamePlayerPort);
                l->channel = 0;
                g_extraSteam[players[k]] = l;
                std::thread(SpecRun, l).detach();
            }
            g_extraPlayers.assign(players.begin() + 1, players.end());
            // Stays joinable: watchers may still come (they spectate from the start state).
            SteamMatchmaking()->SetLobbyData(g_lobby, "player", list.c_str());
            SteamMatchmaking()->SetLobbyData(g_lobby, "start", std::to_string(SteamUser()->GetSteamID().ConvertToUint64()).c_str());
            Go(true, m, int(players.size()) + 1);
            return;
        }
        Emit("ERROR nobody joined yet");
    }
    else if (cmd == "LEAVE" && g_lobby.IsValid())
    {
        SteamMatchmaking()->LeaveLobby(g_lobby);
        g_lobby = CSteamID();
        g_hosting = g_watching = false;
        g_roles.clear();
        g_kicked.clear();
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
        {
            {
                // The game never connected to the relay and its owner is gone: nothing will ever close the game
                // socket, so end here (this helper stayed forever and held port 28100 otherwise).
                std::lock_guard l(g_pendingLock);
                if (g_game == INVALID_SOCKET)
                    break;
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    return 0;
}
#endif

#include "direct.inl"
} // namespace

// Crash: log the faulting stack to stderr (logs/pm_net.log) with symbols from pm_net.pdb, then exit.
#ifndef _WIN32
void CrashSignal(int sig)
{
    std::fprintf(stderr, "[pm_net] CRASH signal %d\n", sig);
    void* frames[32];
    backtrace_symbols_fd(frames, backtrace(frames, 32), 2);
    _exit(3);
}
#else
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
LONG WINAPI CrashLog(EXCEPTION_POINTERS* e)
{
    std::fprintf(stderr, "[pm_net] CRASH %08lX at %p\n", e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    HANDLE proc = GetCurrentProcess(), thread = GetCurrentThread();
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
    SymInitialize(proc, nullptr, TRUE);
    CONTEXT c = *e->ContextRecord;
    STACKFRAME64 f{};
    f.AddrPC.Offset = c.Rip, f.AddrFrame.Offset = c.Rbp, f.AddrStack.Offset = c.Rsp;
    f.AddrPC.Mode = f.AddrFrame.Mode = f.AddrStack.Mode = AddrModeFlat;
    for (int i = 0; i < 24 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, thread, &f, &c, nullptr, SymFunctionTableAccess64,
                                           SymGetModuleBase64, nullptr) && f.AddrPC.Offset; ++i)
    {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO), sym->MaxNameLen = 255;
        DWORD64 d = 0;
        IMAGEHLP_LINE64 line{ sizeof(line) };
        DWORD ld = 0;
        char mod[MAX_PATH] = "?";
        if (const DWORD64 base = SymGetModuleBase64(proc, f.AddrPC.Offset))
            GetModuleFileNameA(HMODULE(base), mod, sizeof(mod));
        const char* m = std::strrchr(mod, '\\');
        std::fprintf(stderr, "    %s!%s", m ? m + 1 : mod, SymFromAddr(proc, f.AddrPC.Offset, &d, sym) ? sym->Name : "?");
        if (SymGetLineFromAddr64(proc, f.AddrPC.Offset, &ld, &line))
            std::fprintf(stderr, " (%s:%lu)", line.FileName, line.LineNumber);
        std::fprintf(stderr, "\n");
    }
    std::fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

int main(int argc, char** argv)
{
#ifdef _WIN32
    SetUnhandledExceptionFilter(CrashLog);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    std::signal(SIGPIPE, SIG_IGN); // a closed peer/game socket: send fails instead of killing us
    for (int s : { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT })
        std::signal(s, CrashSignal);
#endif
    int gameListen = 0, gameConnect = 0, peerListen = 0, peerConnect = 0, control = 0;
    unsigned long long steamPeer = 0;
    bool steamAny = false;
    int specListen = 0, playerListen = 0;
    int directControl = 0, directHost = 0, directPort = 0;
    std::string directJoin, directTag = "test";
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
        else if (a == "--spectate") g_channel = 1;
        else if (a == "--spec-game") g_specGamePort = std::atoi(v), ++i;
        else if (a == "--spec-listen") specListen = std::atoi(v), ++i;
        else if (a == "--player-listen") playerListen = std::atoi(v), ++i;
        else if (a == "--direct-control") directControl = std::atoi(v), ++i;
        else if (a == "--direct-host") directHost = std::atoi(v), ++i;
        else if (a == "--direct-port") directPort = std::atoi(v), ++i;
        else if (a == "--direct-join") directJoin = v, ++i;
        else if (a == "--tag") directTag = v, ++i;
    }
    {
        // The launcher's helper and a game's helper append to one log: mark each start, with the time.
        char when[32] = "";
        const std::time_t t = std::time(nullptr);
        std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", std::localtime(&t));
        Log("=== started %s (%s)", when, control ? "Steam rooms" : directControl ? "direct play" : "relay");
    }
    // Direct play (direct.inl): join codes or addresses over UDP, no Steam.
    if (directControl)
        return direct::ControlMain(uint16_t(directControl));
    if (directHost || !directJoin.empty())
        return direct::CliMain(directHost, directPort, directJoin, directTag, directHost ? gameConnect : gameListen);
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

    if (specListen)
    {
        if (!g_specGamePort)
            g_specGamePort = 28110;
        std::thread(SpecAcceptTcp, uint16_t(specListen), uint16_t(0), 1).detach();
    }
    if (playerListen)
        std::thread(SpecAcceptTcp, uint16_t(playerListen), uint16_t(gameConnect ? gameConnect : 28100), 0).detach();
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
