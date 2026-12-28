// Two-player rollback session (docs/design_online.md, phase 2). Env:
//   PM_NET=host|join, PM_NET_ADDR (join; default 127.0.0.1), PM_NET_PORT (default 28100),
//   PM_NET_START=<reads into scMelee #1> (session barrier, default 120), PM_NET_DELAY=<frames> (default 2).
// The host plays port 1, the joiner port 2; each side's local input is its own port 1 (controller or script).
//
// Start: both instances stop at the barrier frame. The joiner sends one hash per set page; the host answers
// with every page that differs, the main registers, its time base and retrace count, so both continue from
// the host's state (same-input runs differ in ~3000 set pages: leftover menu data, boot-time RNG seeds).
// Then every frame: local input goes out for frame + delay; the remote port uses the received input or a
// prediction (the last one received); a late input that differs from its prediction rewinds to that frame and
// re-simulates (rollback.cpp). Every 120 frames the set's hash is taken at the frame's start (again when a
// rollback re-simulates it) and exchanged once that frame is final ("[net] DESYNC" when two checkpoints in a row differ). The session ends when scMelee ends.
//
// Spectators (PM_NET=spectate, PM_NET_ADDR, PM_NET_SPEC_PORT default PM_NET_PORT + 10): they connect to the
// host's spectator port, get the match rules (MSG_MELEE) when they connect, load the match, and at their own
// barrier get the host's stored session start state (frame 0: page diff against their hashes, registers, time
// base, locked cache) plus the confirmed input log (both ports, every frame since 0). They run the same frames
// a little behind, never predict or roll back, and send their checkpoint hashes to the host, which compares
// them with its final ones ("[net] spectator <id> frame N in sync" / "spectator <id> DESYNC"). The host never
// blocks on a spectator (net::Spec* queue sends on writer threads).
#include "ppc_recomp_shared.h"
#include "transport.h"
#include "session_stats.h"
#include "../memory.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <deque>
#include <map>
#include <string>
#include <tuple>
#include <vector>

extern "C" uint64_t PpcGuestTimebase();
namespace gxbridge { void Submit(); void PresentIdle(); }
namespace online { void SetWaiting(const char* text); void Notice(const char* text); }
int64_t PmReadsInScene(const char* scene, uint32_t visit); // hle/pad.cpp
uint32_t PmSceneVisit();                                   // hle/pad.cpp: visit number of the current scene
namespace timebase { void SetBase(uint64_t base, uint32_t frame); uint32_t GuestRetraceCount(); void SetGuestRetraceCount(uint32_t value); }

namespace rollback
{
void SessionStart();
void SessionStop();
void PageHashes(std::vector<std::pair<uint32_t, uint64_t>>& out, bool startSync);
void ApplyPage(uint32_t guest, const uint8_t* page);
const uint8_t* PageData(uint32_t guest);
void MaskedPage(uint32_t guest, uint8_t* out);
bool PatchPad(uint32_t frame, int port, const uint8_t* pad);
uint64_t SetHash();
void SettleIo(PPCContext& ctx);
}

namespace sched { void DelayRetrace(int us); }
namespace menulock { void Set(bool on); } // rollback.cpp: frame-locked pads outside a match
extern std::filesystem::path g_root;

namespace session
{
bool WaitPresenting(net::Message& m, int timeoutMs);
// Waits for a message of type `want`, skipping what a previous match left in flight (inputs, checkpoints)
// and answering pings. Multi-match sessions keep one connection, so these can still arrive.
bool WaitType(net::Message& m, uint8_t want, int timeoutMs, bool presenting);
namespace
{
enum : uint8_t { MSG_HASHES = 1, MSG_STATE = 2, MSG_INPUT = 3, MSG_CHECK = 4, MSG_PICK = 5, MSG_MELEE = 6, MSG_SPEC_INPUT = 7, MSG_SPEC_END = 8, MSG_SPEC_HELLO = 9, MSG_PING = 10, MSG_PONG = 11,
                 MSG_MENU_START = 12, MSG_MENU_INPUT = 13, MSG_MENU_LEAVE = 14, // 12-14: shared character select
                 MSG_BOOT = 15,   // boot sync: the host's save files (PreBoot)
                 MSG_HELLO = 16,  // host -> each joiner at the link: its port, the player count
                 MSG_STAGE = 17 }; // host -> each joiner as the stage select closes: the stage (StagePicked)
// Net modes (settings.ini net_mode / PM_NET_MODE; the host's choice is used by both sides):
//   0 lockstep: Dolphin-style, wait for every input (no rollback, can pause on a late packet)
//   1 rollback: low delay, up to 8 predicted frames
//   2 smooth (default): delay covering the ping + up to 3 predicted frames for late packets (no pauses)
const int kAheadByMode[3] = { 0, 8, 3 };
// Messages the menu lockstep read but does not handle (MenuHandle): the joiner's MSG_PICK can arrive while the host
// still runs its last lockstep frames (boot sync, 2026-11-14: it was dropped and both sides waited forever).
// WaitNext hands them out first.
std::deque<net::Message> g_stash;
int g_mode = 0;                     // 0 off, 1 host, 2 join, 3 spectate
// Up to 4 players, star-shaped: every joiner links to the host only. Inputs (match and menu) carry their port and
// the host passes each joiner's on to the other joiners, so every side gets every port's input.
bool RelayType(uint8_t t) { return t == MSG_INPUT || t == MSG_MENU_INPUT || t == MSG_MENU_LEAVE; }
void Relay(const net::Message& m)
{
    if (g_mode != 1 || !RelayType(m.type))
        return;
    for (int k = 0; k < net::PeerCount(); ++k)
        if (k != m.from)
            net::SendTo(k, m.type, m.data.data(), m.data.size());
}
// Next message (ms < 0: only if one is there now); the host relays as it receives. fromStash = false: new messages
// only (the menu pump puts what it cannot handle into the stash; taking it back out looped forever).
bool Recv(net::Message& m, int ms, bool fromStash = true)
{
    if (fromStash && !g_stash.empty())
    {
        m = std::move(g_stash.front());
        g_stash.pop_front();
        return true;
    }
    if (!(ms < 0 ? net::Poll(m) : net::Wait(m, ms)))
        return false;
    Relay(m);
    return true;
}
bool WaitNext(net::Message& m, int ms) { return Recv(m, ms); }
const char* const kModeName[3] = { "lockstep", "rollback", "smooth" };
int g_maxAhead = 0;                  // 0 = delay-based ("Dolphin-style": wait for every input, never predict)
uint32_t g_checkEvery = 120;     // PM_NET_CHECK_EVERY
using Pad = std::array<uint8_t, 12>;

int g_delay = 2;
int64_t g_startReads = 120;
bool g_running = false, g_ended = false;
int g_players = 2;                  // players in the session, 2-4 (host: PM_NET_PLAYERS; joiner: from MSG_HELLO)
int g_myPort = 0;                   // host 0; a joiner's port comes with MSG_HELLO
std::map<uint32_t, Pad> g_local;    // my input per frame (already delayed)
std::map<uint32_t, Pad> g_remote[4]; // received inputs per port and frame
std::map<uint32_t, Pad> g_used[4];  // what each remote port got per frame (received or predicted)
int64_t g_lastRemoteP[4] = { -1, -1, -1, -1 }; // newest frame with a received input, per port
// The ports whose checkpoints this side compares: the host every joiner's, a joiner the host's.
std::map<uint32_t, uint64_t> g_myChecks, g_peerChecks[4], g_pending; // g_pending: hashed, not yet final
std::map<uint32_t, std::vector<uint8_t>> g_snaps; // PM_NET_DUMP: raw set (guest, page) per checkpoint until compared
uint32_t g_rollbacks = 0, g_rolledFrames = 0, g_stalls = 0;
uint32_t g_meleeVisit = 0;          // the scMelee visit MatchSetup ran on: the session runs in that one
bool g_lastDiffered = false;             // the previous checkpoint differed (CompareChecks)
bool g_desync = false;                   // two differing checkpoints in a row, until one matches again
uint32_t g_matchNo = 0;                  // matches played in this session (0 = first)
uint32_t g_preMelee = 0, g_preSel = 0;   // MatchSetup: where this side's own records were
bool g_restorePending = false;
std::vector<uint8_t> g_preRecords;       // ...and what they held before the online setup
std::vector<uint8_t> g_preSelRecords;    // gmSelCharData +0xB8 as this side's CSS left it

void RestoreLocalSetup()
{
    constexpr uint32_t kRecords = 0x98, kRecord = 0x5C;
    if (g_preRecords.size() != 4 * kRecord || std::getenv("PM_NET_NO_RESTORE"))
        return;
    // Fresh pointers: the game reallocates these between scenes (writing through the match's old gmSelCharData
    // address corrupted the next match's heap: crashes loading match 2).
    const uint32_t gg = mem::Read32(0x805A00E0);
    g_preMelee = gg ? mem::Read32(gg + 8) : 0;
    g_preSel = gg ? mem::Read32(gg + 0x10) : 0;
    if (!g_preMelee)
        return;
    std::memcpy(mem::Host(g_preMelee + kRecords), g_preRecords.data(), g_preRecords.size());
    mem::MarkDirty(g_preMelee + kRecords, uint32_t(g_preRecords.size()));
    // gmSelCharData gets its own bytes back, not the match records: it holds the CSS's picks as made (e.g. Random,
    // resolved to a fighter only in the match records). Match records there left CSS #2 inconsistent and match 2
    // crashed loading (null in fn_800B7184 / ResFile::Init from the HUD setup).
    if (g_preSel && g_preSelRecords.size() == g_preRecords.size())
    {
        std::memcpy(mem::Host(g_preSel + 0xB8), g_preSelRecords.data(), g_preSelRecords.size());
        mem::MarkDirty(g_preSel + 0xB8, uint32_t(g_preSelRecords.size()));
    }
}

// Telemetry + time sync. Inputs carry: the sender's frame advantage, its send time, the newest send time it
// received from us and how long it held it (round trip = now - echo - held).
using Clock = std::chrono::steady_clock;
const Clock::time_point g_t0 = Clock::now();
uint32_t NowMs() { return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_t0).count()); }
double g_rttMs = -1;                     // smoothed round trip
int g_localAdv = 0, g_remoteAdv = 0;     // frames each side runs ahead of the other's last input
int g_remoteAdvP[4] = {};                // per port (direct peers only: the host's for a joiner, each joiner's for the host)
double g_skew = 0;                       // smoothed (local - remote) / 2: > 0 = we run ahead
uint32_t g_peerSendMs[4] = {}, g_peerRecvAt[4] = {}; // per port (direct peers)
uint32_t g_maxRollback = 0, g_rbWindowStart = 0, g_rbWindowCount = 0;
// Pacing stats since the last "in sync" line: wall time between live frames and raw ping samples (stutter reports).
double g_frameMaxMs = 0, g_rttMin = 1e9, g_rttMax = 0;
uint32_t g_slowFrames = 0;
std::chrono::steady_clock::time_point g_lastFrameAt{};
double g_rbPerSec = 0;
int g_delayWanted = -1;                  // settings.ini net_delay / PM_NET_DELAY; -1 = auto from the ping
int g_netMode = 2;

// Host: what spectators get. The session start state (taken in Begin, before frame 0 runs), the match rules
// (MatchSetup) and the confirmed input log (frame f = g_log[f]: port 1, port 2).
struct StartState
{
    bool ready = false;
    uint64_t tb = 0;
    uint32_t retrace = 0;
    PPCContext ctx{};
    std::map<uint32_t, uint64_t> hashes;    // set page -> hash (start sync set)
    std::map<uint32_t, std::vector<uint8_t>> pages;
    std::vector<uint8_t> lc;                // locked cache
};
StartState g_start;
std::vector<uint8_t> g_head;                // gmGlobalModeMelee head after MatchSetup
std::vector<std::array<std::array<uint8_t, 12>, 4>> g_log; // all 4 ports (unused ones unplugged)
std::map<int, size_t> g_specLive;           // spectator id -> log entries sent
std::vector<int> g_specWaitHead;            // connected before MatchSetup
std::map<int, std::vector<uint8_t>> g_specHashes; // MSG_HASHES received before the start state existed
std::map<uint32_t, uint64_t> g_finalChecks; // host: final checkpoint hashes (spectator compare)
std::map<std::pair<int, uint32_t>, uint64_t> g_specChecks; // spectator checkpoint hashes not compared yet
// Spectator: inputs per frame (all 4 ports).
std::map<uint32_t, std::array<std::array<uint8_t, 12>, 4>> g_spec;
uint32_t g_specEnd = UINT32_MAX;            // spectator: the host's session ended at this frame (MSG_SPEC_END)

Pad Neutral()
{
    Pad p{};
    p[0] = 0x00, p[1] = 0x80; // buttons: USE_ORIGIN only; analog centred; err 0 (connected)
    return p;
}

// Unused ports: nothing plugged in.
Pad Unplugged()
{
    Pad p{};
    p[10] = 0xFF; // PAD_ERR_NO_CONTROLLER
    return p;
}

int MyPort() { return g_myPort; }
// The other players' ports.
bool Remote(int port) { return port < g_players && port != g_myPort; }
// Newest frame every other player's input is known for.
int64_t LastRemote()
{
    int64_t v = INT64_MAX;
    for (int q = 0; q < g_players; ++q)
        if (Remote(q))
            v = std::min(v, g_lastRemoteP[q]);
    return v == INT64_MAX ? -1 : v;
}
// The port a message is about: relayed inputs carry it (first byte); other messages come from the direct peer.
int PortOf(const net::Message& m) { return g_mode == 1 ? m.from + 1 : 0; }

void Config()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    const char* m = std::getenv("PM_NET");
    g_mode = !m ? 0 : !std::strcmp(m, "host") ? 1 : !std::strcmp(m, "join") ? 2 : !std::strcmp(m, "spectate") ? 3 : 0;
    {
        std::ifstream f(g_root / "settings.ini"); // launcher Settings / Online panel
        std::string line;
        while (std::getline(f, line))
            if (line.rfind("net_delay=", 0) == 0)
                g_delayWanted = line.substr(10) == "auto" ? -1 : std::clamp(std::atoi(line.c_str() + 10), 0, 8);
            else if (line.rfind("net_mode=", 0) == 0)
                g_netMode = line.substr(9) == "rollback" ? 1 : line.substr(9) == "lockstep" ? 0 : 2;
    }
    if (const char* e = std::getenv("PM_NET_DELAY"))
        g_delayWanted = std::clamp(std::atoi(e), 0, 8);
    if (const char* e = std::getenv("PM_NET_MODE"))
        g_netMode = !std::strcmp(e, "rollback") ? 1 : !std::strcmp(e, "lockstep") ? 0 : 2;
    g_maxAhead = kAheadByMode[g_netMode];
    if (g_delayWanted >= 0)
        g_delay = g_delayWanted;
    if (const char* e = std::getenv("PM_NET_CHECK_EVERY"))
        g_checkEvery = uint32_t(std::max(1, std::atoi(e)));
    if (const char* e = std::getenv("PM_NET_START"))
        g_startReads = std::atoll(e);
    if (const char* e = std::getenv("PM_NET_PLAYERS"); e && g_mode == 1)
        g_players = std::clamp(std::atoi(e), 2, 4);
}

uint16_t Port()
{
    const char* e = std::getenv("PM_NET_PORT");
    return uint16_t(e ? std::atoi(e) : 28100);
}

uint16_t SpecPort()
{
    const char* e = std::getenv("PM_NET_SPEC_PORT");
    return uint16_t(e ? std::atoi(e) : Port() + 10);
}

const char* PeerAddr() { return std::getenv("PM_NET_ADDR") ? std::getenv("PM_NET_ADDR") : "127.0.0.1"; }

// The session's PADRead result: the players' ports from the session, the rest unplugged. Host, joiners and
// spectators all write it through here so the bytes match exactly.
void WritePads(uint8_t* base, uint32_t status, const std::array<Pad, 4>& pads)
{
    mem::MarkDirty(status, 48);
    for (int port = 0; port < 4; ++port)
        std::memcpy(base + status + 12 * port, (port < g_players ? pads[port] : Unplugged()).data(), 12);
}

template <class T> void Put(std::vector<uint8_t>& b, const T& v)
{
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    b.insert(b.end(), p, p + sizeof(T));
}
template <class T> T Get(const uint8_t*& p)
{
    T v;
    std::memcpy(&v, p, sizeof(T));
    p += sizeof(T);
    return v;
}

void SendInput(uint32_t frame, const Pad& pad)
{
    for (int k = 0; k < (g_mode == 1 ? net::PeerCount() : 1); ++k)
    {
        const int peerPort = g_mode == 1 ? k + 1 : 0;
        std::vector<uint8_t> b;
        Put(b, uint8_t(g_myPort));
        Put(b, frame);
        b.insert(b.end(), pad.begin(), pad.end());
        const uint32_t now = NowMs();
        Put(b, int16_t(g_localAdv));
        Put(b, now);
        Put(b, g_peerSendMs[peerPort]);
        Put(b, uint16_t(g_peerSendMs[peerPort] ? std::min<uint32_t>(now - g_peerRecvAt[peerPort], 0xFFFF) : 0));
        if (g_mode == 1)
            net::SendTo(k, MSG_INPUT, b.data(), b.size());
        else
            net::Send(MSG_INPUT, b.data(), b.size());
    }
}

// Handles one message; returns the earliest frame whose prediction was wrong (or UINT32_MAX).
uint32_t Handle(const net::Message& m)
{
    const uint8_t* p = m.data.data();
    if (m.type == MSG_INPUT && m.data.size() >= 17)
    {
        const int port = Get<uint8_t>(p);
        if (!Remote(port))
            return UINT32_MAX;
        const uint32_t f = Get<uint32_t>(p);
        Pad pad;
        std::memcpy(pad.data(), p, 12);
        g_remote[port][f] = pad;
        g_lastRemoteP[port] = std::max<int64_t>(g_lastRemoteP[port], f);
        // Timing fields: only from the direct peer (a relayed input's echo times are for the host, not us).
        if (m.data.size() >= 17 + 12 && port == (g_mode == 1 ? m.from + 1 : 0))
        {
            p += 12;
            g_remoteAdvP[port] = Get<int16_t>(p);
            const uint32_t sent = Get<uint32_t>(p), echo = Get<uint32_t>(p);
            const uint16_t held = Get<uint16_t>(p);
            const uint32_t now = NowMs();
            if (sent >= g_peerSendMs[port])
                g_peerSendMs[port] = sent, g_peerRecvAt[port] = now;
            if (echo && now >= echo + held)
            {
                const double rtt = double(now - echo - held);
                g_rttMin = std::min(g_rttMin, rtt), g_rttMax = std::max(g_rttMax, rtt);
                g_rttMs = g_rttMs < 0 ? rtt : g_rttMs * 0.9 + rtt * 0.1;
            }
        }
        if (auto u = g_used[port].find(f); u != g_used[port].end() && u->second != pad)
            return f;
    }
    else if (m.type == MSG_CHECK && m.data.size() >= 12)
    {
        const uint32_t f = Get<uint32_t>(p);
        g_peerChecks[PortOf(m)][f] = Get<uint64_t>(p);
    }
    return UINT32_MAX;
}

bool g_lastDifferedP[4] = {};
std::map<uint32_t, int> g_compared; // checkpoint -> ports compared so far
void CompareChecks()
{
    for (int q = 0; q < g_players; ++q)
    {
    if (!(g_mode == 1 ? Remote(q) : q == 0))
        continue;
    auto& peerChecks = g_peerChecks[q];
    bool& g_lastDiffered = g_lastDifferedP[q];
    for (auto it = peerChecks.begin(); it != peerChecks.end();)
    {
        if (auto mine = g_myChecks.find(it->first); mine != g_myChecks.end())
        {
            // One differing checkpoint alone is not a desync: dead scratch (a struct copy with stale stack
            // bytes, e.g. Tmp 8105DBCC) can differ for a frame and is rewritten before any read. Diverged
            // game state stays different, so two checkpoints in a row = DESYNC.
            const bool differs = mine->second != it->second;
            if (differs)
            {
                std::printf("[net] %s at frame %u (%016llX here, %016llX at P%d)\n", g_lastDiffered ? "DESYNC" : "checkpoint differs",
                    it->first, (unsigned long long)mine->second, (unsigned long long)it->second, q + 1);
                static int written = 0;
                if (auto sn = g_snaps.find(it->first); sn != g_snaps.end() && written++ < 2)
                    if (FILE* f = std::fopen((std::string(std::getenv("PM_NET_DUMP")) + "." + std::to_string(it->first) + ".raw").c_str(), "wb"))
                    {
                        std::fwrite(sn->second.data(), 1, sn->second.size(), f);
                        std::fclose(f);
                    }
                // First desync: all of MEM1 and MEM2 as they are now (<prefix>.<frame>.mem1/.mem2), to find
                // diverged state outside the set.
                if (written == 1)
                    for (auto [base, size, ext] : { std::tuple{ mem::MEM1_BASE, mem::MEM1_SIZE, ".mem1" },
                             std::tuple{ mem::MEM2_BASE, mem::MEM2_SIZE, ".mem2" } })
                        if (FILE* f = std::fopen((std::string(std::getenv("PM_NET_DUMP")) + "." + std::to_string(it->first) + ext).c_str(), "wb"))
                        {
                            std::fwrite(mem::Host(base), 1, size, f);
                            std::fclose(f);
                        }
            }
            g_desync = differs && g_lastDiffered ? true : !differs ? false : g_desync;
            g_lastDiffered = differs;
            if (!differs)
                std::printf("[net] frame %u in sync (rollbacks %u, re-simulated frames %u, stalls %u, ping %.0f ms, "
                            "skew %.2f, delay %d, max rollback %u)\n", it->first, g_rollbacks, g_rolledFrames, g_stalls,
                            g_rttMs, g_skew, g_delay, g_maxRollback);
            if (!differs)
                std::printf("[net] pacing: longest frame %.1f ms, %u frames over 25 ms, ping samples %.0f-%.0f ms\n",
                            g_frameMaxMs, g_slowFrames, g_rttMin < 1e9 ? g_rttMin : 0.0, g_rttMax);
            g_frameMaxMs = 0, g_slowFrames = 0, g_rttMin = 1e9, g_rttMax = 0;
            std::fflush(stdout);
            // Forget the checkpoint once every port this side compares has been compared.
            if (++g_compared[it->first] >= (g_mode == 1 ? g_players - 1 : 1))
            {
                g_snaps.erase(g_snaps.begin(), g_snaps.upper_bound(it->first));
                g_compared.erase(it->first);
                g_myChecks.erase(mine);
            }
            it = peerChecks.erase(it);
        }
        else
            ++it;
    }
    }
}

Pad Predict(int port, uint32_t frame)
{
    auto it = g_remote[port].upper_bound(frame);
    if (it == g_remote[port].begin())
        return Neutral();
    return std::prev(it)->second;
}

// Right after the link: the host tells each joiner its port (joiner order + 2) and the player count.
bool Hello()
{
    if (g_mode == 1)
    {
        for (int k = 0; k < net::PeerCount(); ++k)
        {
            const uint8_t d[2] = { uint8_t(k + 1), uint8_t(g_players) };
            net::SendTo(k, MSG_HELLO, d, 2);
        }
        return true;
    }
    if (g_mode != 2)
        return true;
    net::Message m;
    for (auto end = Clock::now() + std::chrono::seconds(30); Clock::now() < end && net::Connected();)
        if (net::Wait(m, 100))
        {
            if (m.type == MSG_HELLO && m.data.size() >= 2)
            {
                g_myPort = std::clamp<int>(m.data[0], 1, 3);
                g_players = std::clamp<int>(m.data[1], 2, 4);
                std::printf("[net] you are P%d of %d players\n", g_myPort + 1, g_players);
                std::fflush(stdout);
                return true;
            }
            g_stash.push_back(std::move(m));
        }
    std::printf("[net] no hello from the host\n");
    net::Close();
    return false;
}

bool Link()
{
    if (net::Connected())
        return true;
    // The other player may still be on their CSS: keep presenting frames while waiting.
    auto idle = [] {
        online::SetWaiting("Waiting for the other player...");
        gxbridge::PresentIdle();
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    };
    const bool ok = g_mode == 1 ? net::Listen(Port(), idle, g_players - 1) : net::Connect(PeerAddr(), g_mode == 3 ? SpecPort() : Port(), idle);
    online::SetWaiting(nullptr);
    return ok && Hello();
}

bool SpecBeforeFrame(uint32_t frame);

bool Begin(PPCContext& ctx)
{
    if (!Link())
        return false;
    rollback::SettleIo(ctx);
    std::vector<std::pair<uint32_t, uint64_t>> mine;
    rollback::PageHashes(mine, true);
    net::Message m;
    if (g_mode == 2 || g_mode == 3)
    {
        std::vector<uint8_t> b;
        for (auto& [g, h] : mine)
            Put(b, g), Put(b, h);
        net::Send(MSG_HASHES, b.data(), b.size());
        // A spectator may wait long: the host sends the start state only once its own session started.
        if (!WaitType(m, MSG_STATE, g_mode == 3 ? 600000 : 120000, g_mode == 3))
            return false;
        const uint8_t* p = m.data.data();
        const uint64_t tb = Get<uint64_t>(p);
        const uint32_t retrace = Get<uint32_t>(p);
        std::memcpy(&ctx, p, sizeof(PPCContext));
        ctx.fpscr.setcsr(ctx.fpscr.csr); // host FP mode follows the received context
        p += sizeof(PPCContext);
        const uint32_t n = Get<uint32_t>(p);
        gxbridge::Submit(); // pending GX commands reference display lists the host's pages replace
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t g = Get<uint32_t>(p);
            rollback::ApplyPage(g, p);
            p += 4096;
        }
        if (size_t(p - m.data.data()) + mem::LOCKED_CACHE_SIZE <= m.data.size())
            std::memcpy(mem::Host(mem::LOCKED_CACHE), p, mem::LOCKED_CACHE_SIZE);
        timebase::SetBase(tb, 0);
        timebase::SetGuestRetraceCount(retrace);
        std::printf("[net] state from the host: %u pages\n", n);
    }
    else
    {
        const uint64_t tb = PpcGuestTimebase();
        // Every joiner's page hashes, then each gets the pages it lacks.
        std::map<int, std::vector<uint8_t>> hashes;
        while (int(hashes.size()) < g_players - 1)
        {
            if (!WaitType(m, MSG_HASHES, 120000, false) || m.type != MSG_HASHES)
                return false;
            hashes[m.from] = std::move(m.data);
        }
        for (auto& [peer, hd] : hashes)
        {
        std::map<uint32_t, uint64_t> theirs;
        for (const uint8_t* p = hd.data(); p + 12 <= hd.data() + hd.size();)
        {
            const uint32_t g = Get<uint32_t>(p);
            theirs[g] = Get<uint64_t>(p);
        }
        std::vector<uint8_t> b;
        Put(b, tb);
        Put(b, timebase::GuestRetraceCount());
        b.insert(b.end(), reinterpret_cast<const uint8_t*>(&ctx), reinterpret_cast<const uint8_t*>(&ctx) + sizeof(PPCContext));
        std::vector<uint32_t> send;
        for (auto& [g, h] : mine)
            if (auto t = theirs.find(g); t == theirs.end() || t->second != h)
                send.push_back(g);
        Put(b, uint32_t(send.size()));
        for (uint32_t g : send)
        {
            Put(b, g);
            const uint8_t* d = rollback::PageData(g);
            b.insert(b.end(), d, d + 4096);
        }
        b.insert(b.end(), mem::Host(mem::LOCKED_CACHE), mem::Host(mem::LOCKED_CACHE) + mem::LOCKED_CACHE_SIZE);
        net::SendTo(peer, MSG_STATE, b.data(), b.size());
        std::printf("[net] state to P%d: %zu of %zu pages differ\n", peer + 2, send.size(), mine.size());
        }
        timebase::SetBase(tb, 0);
        // Kept for spectators (they start from this frame 0 whenever they arrive).
        g_start = StartState{};
        g_start.tb = tb;
        g_start.retrace = timebase::GuestRetraceCount();
        g_start.ctx = ctx;
        for (auto& [g, h] : mine)
        {
            g_start.hashes[g] = h;
            const uint8_t* d = rollback::PageData(g);
            g_start.pages[g].assign(d, d + 4096);
        }
        g_start.lc.assign(mem::Host(mem::LOCKED_CACHE), mem::Host(mem::LOCKED_CACHE) + mem::LOCKED_CACHE_SIZE);
        g_start.ready = true;
        g_log.clear();
        g_finalChecks.clear();
        g_specLive.clear(); // spectators of an earlier match restart from their next MSG_HASHES
        g_specChecks.clear();
    }
    if (g_mode == 3)
    {
        g_spec.clear();
        g_specEnd = UINT32_MAX;
    }
    rollback::SessionStart();
    if (g_mode != 3)
        for (int f = 0; f < g_delay; ++f)
        {
            g_local[uint32_t(f)] = Neutral();
            SendInput(uint32_t(f), Neutral());
        }
    g_lastDiffered = false;
    for (bool& d : g_lastDifferedP)
        d = false;
    // Frame 0 starts right after Begin, without a BeforeFrame: its inputs must be here now.
    if (g_mode == 3 && !SpecBeforeFrame(0))
        return false;
    if (g_mode == 3)
        std::printf("[net] session started (spectator)\n");
    else
        std::printf("[net] session started (%s, port %d, input delay %d)\n", g_mode == 1 ? "host" : "join", MyPort() + 1, g_delay);
    std::fflush(stdout);
    return true;
}
// Host: the start state for one spectator (pages that differ from its hashes) and the input log so far.
void SpecStart(int id, const std::vector<uint8_t>& hashes)
{
    std::map<uint32_t, uint64_t> theirs;
    for (const uint8_t* p = hashes.data(); p + 12 <= hashes.data() + hashes.size();)
    {
        const uint32_t g = Get<uint32_t>(p);
        theirs[g] = Get<uint64_t>(p);
    }
    std::vector<uint8_t> b;
    Put(b, g_start.tb);
    Put(b, g_start.retrace);
    b.insert(b.end(), reinterpret_cast<const uint8_t*>(&g_start.ctx), reinterpret_cast<const uint8_t*>(&g_start.ctx) + sizeof(PPCContext));
    uint32_t n = 0;
    const size_t at = b.size();
    Put(b, n);
    for (auto& [g, h] : g_start.hashes)
        if (auto t = theirs.find(g); t == theirs.end() || t->second != h)
        {
            Put(b, g);
            b.insert(b.end(), g_start.pages[g].begin(), g_start.pages[g].end());
            ++n;
        }
    std::memcpy(b.data() + at, &n, 4);
    b.insert(b.end(), g_start.lc.begin(), g_start.lc.end());
    net::SpecSend(id, MSG_STATE, b.data(), b.size());
    g_specLive[id] = 0;
    std::printf("[net] spectator %d: start state %u of %zu pages\n", id, n, g_start.hashes.size());
    std::fflush(stdout);
}

void SpecCompare()
{
    for (auto it = g_specChecks.begin(); it != g_specChecks.end();)
    {
        auto mine = g_finalChecks.find(it->first.second);
        if (mine == g_finalChecks.end())
        {
            ++it;
            continue;
        }
        if (mine->second == it->second)
            std::printf("[net] spectator %d frame %u in sync\n", it->first.first, it->first.second);
        else
            std::printf("[net] spectator %d DESYNC at frame %u (%016llX here, %016llX there)\n", it->first.first,
                it->first.second, (unsigned long long)mine->second, (unsigned long long)it->second);
        std::fflush(stdout);
        it = g_specChecks.erase(it);
    }
}

// Host, every frame start (before and during the session): spectator events, start states, new log entries.
void PumpSpectators()
{
    if (g_mode != 1)
        return;
    int id;
    net::Message m;
    while (net::SpecPoll(id, m))
    {
        if (m.type == 0)
        {
            if (!g_head.empty())
                net::SpecSend(id, MSG_MELEE, g_head.data(), g_head.size());
            else
                g_specWaitHead.push_back(id);
        }
        else if (m.type == MSG_HASHES)
        {
            if (g_start.ready)
                SpecStart(id, m.data);
            else
                g_specHashes[id] = std::move(m.data);
        }
        else if (m.type == MSG_CHECK && m.data.size() >= 12)
        {
            const uint8_t* p = m.data.data();
            const uint32_t f = Get<uint32_t>(p);
            g_specChecks[{ id, f }] = Get<uint64_t>(p);
        }
    }
    if (!g_head.empty())
    {
        for (int w : g_specWaitHead)
            net::SpecSend(w, MSG_MELEE, g_head.data(), g_head.size());
        g_specWaitHead.clear();
    }
    if (g_start.ready)
    {
        for (auto& [w, h] : g_specHashes)
            SpecStart(w, h);
        g_specHashes.clear();
    }
    // Confirmed frames (both inputs known) into the log; every live spectator gets what it has not seen.
    if (g_running)
        for (;;)
        {
            const uint32_t f = uint32_t(g_log.size());
            if (int64_t(f) > LastRemote() || !g_local.count(f))
                break;
            std::array<Pad, 4> e;
            bool all = true;
            for (int q = 0; q < 4; ++q)
                if (q == g_myPort)
                    e[q] = g_local[f];
                else if (q >= g_players)
                    e[q] = Unplugged();
                else if (g_remote[q].count(f))
                    e[q] = g_remote[q][f];
                else
                    all = false;
            if (!all)
                break;
            g_log.push_back(e);
        }
    for (auto& [w, sent] : g_specLive)
        if (sent < g_log.size())
        {
            std::vector<uint8_t> b;
            for (; sent < g_log.size(); ++sent)
            {
                Put(b, uint32_t(sent));
                for (auto& pad : g_log[sent])
                    b.insert(b.end(), pad.begin(), pad.end());
            }
            net::SpecSend(w, MSG_SPEC_INPUT, b.data(), b.size());
        }
    SpecCompare();
}

// Spectator: received input log entries into g_spec.
void SpecInputs(const net::Message& m)
{
    if (m.type == MSG_SPEC_END && m.data.size() >= 4)
        std::memcpy(&g_specEnd, m.data.data(), 4);
    if (m.type != MSG_SPEC_INPUT)
        return;
    for (const uint8_t* p = m.data.data(); p + 52 <= m.data.data() + m.data.size();)
    {
        const uint32_t f = Get<uint32_t>(p);
        auto& e = g_spec[f];
        for (auto& pad : e)
            std::memcpy(pad.data(), p, 12), p += 12;
    }
}

// Spectator frame start: wait (presenting) until this frame's inputs are in; false when they never come.
bool SpecBeforeFrame(uint32_t frame)
{
    net::Message m;
    while (net::Poll(m))
        SpecInputs(m);
    if (!g_spec.count(frame))
    {
        online::SetWaiting("Waiting for the players...");
        while (!g_spec.count(frame) && frame < g_specEnd)
        {
            if (net::Wait(m, 16))
                SpecInputs(m);
            else if (!net::Connected())
                break;
            else
                gxbridge::PresentIdle();
        }
        online::SetWaiting(nullptr);
    }
    g_spec.erase(g_spec.begin(), g_spec.lower_bound(frame > 8 ? frame - 8 : 0));
    return g_spec.count(frame) != 0;
}
} // namespace

// The in-game Online menu (net/online_overlay.cpp) got GO from its Steam lobby: run a session as host (1) or
// joiner (2) or spectator (3) from the next scMelee, like PM_NET=host|join|spectate.
void Arm(int mode, int players)
{
    Config();
    g_mode = mode;
    g_ended = false;
    if (mode == 1)
        g_players = std::clamp(players, 2, 4); // a joiner learns it from MSG_HELLO
}

bool Enabled()
{
    Config();
    return g_mode != 0 && !g_ended;
}

Stats GetStats()
{
    Stats st;
    st.running = g_running;
    st.spectating = g_mode == 3;
    st.pingMs = g_rttMs;
    st.delay = g_delay;
    st.skew = g_skew;
    st.rollbacks = g_rollbacks, st.rolledFrames = g_rolledFrames, st.maxRollback = g_maxRollback, st.stalls = g_stalls;
    st.rollbacksPerSec = g_rbPerSec;
    st.desync = g_desync;
    st.frame = uint32_t(std::max<int64_t>(0, LastRemote()));
    return st;
}

bool Spectating()
{
    Config();
    return g_mode == 3 && !g_ended;
}

// net::Wait that keeps the window alive (frames with the overlay's waiting line) while the other player is
// still on their CSS / stage select.
bool WaitType(net::Message& m, uint8_t want, int timeoutMs, bool presenting)
{
    // Waiting for the start state (Begin): with 3-4 players the others may already run this match and their inputs
    // (relayed by the host) arrive first. They are kept for the session (were dropped: that joiner predicted those
    // frames forever and desynced, 2026-11-14). Other waits drop inputs (a finished match's).
    std::vector<net::Message> keep;
    auto done = [&](bool r) {
        g_stash.insert(g_stash.begin(), std::make_move_iterator(keep.begin()), std::make_move_iterator(keep.end()));
        return r;
    };
    const auto until = Clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;)
    {
        const int left = int(std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count());
        if (left <= 0 || !(presenting ? WaitPresenting(m, left) : WaitNext(m, left)))
            return done(false);
        if (m.type == want)
            return done(true);
        if (m.type == MSG_PING)
            net::Send(MSG_PONG, m.data.data(), m.data.size());
        else if (want == MSG_STATE && (m.type == MSG_INPUT || m.type == MSG_CHECK))
            keep.push_back(std::move(m));
        else if (m.type != MSG_INPUT && m.type != MSG_CHECK && m.type != MSG_PONG && (m.type < MSG_MENU_START || m.type > MSG_MENU_LEAVE))
            return done(true); // something else: let the caller decide (it checks the type)
    }
}

bool WaitPresenting(net::Message& m, int timeoutMs)
{
    online::SetWaiting("Waiting for the other player...");
    bool got = false;
    // Real time, not 16 ms per pass: headless (PM_NO_GPU) PresentIdle returns at once.
    const auto until = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < until && net::Connected())
    {
        if (WaitNext(m, 16))
        {
            got = true;
            break;
        }
        gxbridge::PresentIdle();
    }
    online::SetWaiting(nullptr);
    return got;
}

// scMelee starts (hle/pad.cpp PmPadScene, before any match load): both players picked on their own CSS with
// their pad on port 1. The joiner sends its port-1 pick (gmGlobalModeMelee player record +0x98, 0x5C bytes:
// slot id, state, costume); the host makes it port 2's human and sends its whole gmGlobalModeMelee head
// (rules, stage +0x1A, 4 player records), which the joiner takes over. Both then load the same match.
// Scene change report (hle/pad.cpp PmPadScene), before the new scene initializes. This side's own setup goes back
// as the next character select starts: restored from its first read instead, the CSS had already built its
// player areas (and preloaded fighters) from the online records, and match 2 crashed loading (ResFile::Init).
bool SharedCss();
void MenuScene(const std::string& scene);
void OnScene(const std::string& scene)
{
    MenuScene(scene);
    if (SharedCss())
    {
        g_restorePending = false; // shared CSS: both sides already hold the same setup
        return;
    }
    // Tried 2026-11-13: making port 2 a CPU here (gmSelCharData state byte 1) shows "CPU" on the card but the CSS
    // creates no fighter token, so START still needs the player to add the CPU by hand.
    if (scene != "scSelctCharacter" || !g_restorePending)
        return;
    g_restorePending = false;
    RestoreLocalSetup();
    std::printf("[net] character select: this side's own setup restored for match %u\n", g_matchNo + 1);
}

// The stage select closed (hle/pad.cpp, before the loading scene reads the pick): everybody takes the host's stage now.
// With MatchSetup alone (up to 0.1.24) the stage changed only as scMelee started. For stages whose layout changes (19
// and 25) the loading scene has made a stage-change task by then: a joiner whose own random pick was one of them waited
// in the match for ever with no fighter created, and it was DESYNC from the first checkpoints on (two PCs, 2026-12-28).
// The other way round the joiner lacks the task. PM_NET_OLD_STAGE=1: off (A/B tests).
std::vector<uint8_t> g_specRules; // spectator: the match head, received here and used by MatchSetup
void SetStage(uint32_t gg, uint32_t melee, uint16_t kind)
{
    mem::Write16(melee + 0x1A, kind), mem::MarkDirty(melee + 0x1A, 2);
    if (const uint32_t stageSel = mem::Read32(gg + 0x14)) // the stage select's own copy
        mem::Write32(stageSel + 0x20, kind), mem::MarkDirty(stageSel + 0x20, 4);
}
void StagePicked()
{
    Config();
    static const bool off = std::getenv("PM_NET_OLD_STAGE") != nullptr;
    if (off || g_mode == 0 || g_ended || g_running || (g_mode != 3 && !SharedCss()))
        return;
    const uint32_t gg = mem::Read32(0x805A00E0), melee = gg ? mem::Read32(gg + 8) : 0;
    if (!melee || !Link())
        return;
    const uint16_t own = mem::Read16(melee + 0x1A);
    net::Message m;
    if (g_mode == 1)
    {
        uint16_t kind = own;
        if (kind == 53) // a stage built in the stage builder: the other players do not have its file
        {
            std::printf("[net] custom stages do not work online: Final Destination instead\n");
            SetStage(gg, melee, kind = 2);
        }
        net::Send(MSG_STAGE, &kind, sizeof kind);
        std::printf("[net] stage %u for everybody\n", kind);
    }
    else if (g_mode == 2)
    {
        if (!WaitType(m, MSG_STAGE, 300000, true) || m.type != MSG_STAGE || m.data.size() != 2)
        {
            std::printf("[net] no stage from the host (type %u, connected %d)\n", unsigned(m.type), int(net::Connected()));
            if (net::Connected())
                g_stash.push_front(std::move(m)); // not ours: the next wait handles it
            return;
        }
        uint16_t kind;
        std::memcpy(&kind, m.data.data(), 2);
        SetStage(gg, melee, kind);
        std::printf("[net] stage %u from the host (own pick %u)\n", kind, own);
    }
    else
    {
        // Something must go out first: a host relay opens our game connection on our first message (Steam).
        const uint8_t hello = 1;
        net::Send(MSG_SPEC_HELLO, &hello, 1);
        if (!WaitPresenting(m, 600000) || m.type != MSG_MELEE || m.data.size() < 0x1C)
            return; // MatchSetup reports it
        uint16_t kind;
        std::memcpy(&kind, m.data.data() + 0x1A, 2);
        SetStage(gg, melee, uint16_t(kind >> 8 | kind << 8)); // guest byte order
        g_specRules = std::move(m.data);
        std::printf("[net] stage %u from the host (spectator, own pick %u)\n", mem::Read16(melee + 0x1A), own);
    }
    std::fflush(stdout);
}

void MatchSetup()
{
    Config();
    if (g_mode == 0 || g_ended || g_running)
        return;
    constexpr uint32_t kRecords = 0x98, kRecord = 0x5C, kHead = kRecords + 4 * kRecord;
    if (g_mode == 1)
    {
        net::SpecServe(SpecPort());
        g_head.clear();
    }
    const uint32_t gg = mem::Read32(0x805A00E0), melee = gg ? mem::Read32(gg + 8) : 0;
    if (!melee || !Link())
    {
        std::printf("[net] match setup failed (no peer)\n");
        return;
    }
    const uint32_t sel = mem::Read32(gg + 0x10); // gmSelCharData: copy of the records at +0xB8
    // This side's own character-select setup, put back when the match ends (RestoreLocalSetup): the online
    // records (P2 = human on controller 2, the other side's picks) must not reach the next character select.
    g_preMelee = melee, g_preSel = sel;
    g_preRecords.assign(mem::Host(melee + kRecords), mem::Host(melee + kRecords) + 4 * kRecord);
    if (sel)
        g_preSelRecords.assign(mem::Host(sel + 0xB8), mem::Host(sel + 0xB8) + 4 * kRecord);
    else
        g_preSelRecords.clear();
    net::Message m;
    if (g_mode == 3)
    {
        // Something must go out first: a host relay opens our game connection on our first message (Steam).
        const uint8_t hello = 1;
        const bool early = !g_specRules.empty(); // StagePicked got them
        if (early)
            m.type = MSG_MELEE, m.data = std::move(g_specRules), g_specRules.clear();
        else
            net::Send(MSG_SPEC_HELLO, &hello, 1);
        if ((!early && !WaitPresenting(m, 600000)) || m.type != MSG_MELEE || m.data.size() != kHead)
        {
            std::printf("[net] match setup: no rules from the host (spectator, offline match)\n");
            g_ended = true;
            return;
        }
        std::memcpy(mem::Host(melee), m.data.data(), kHead);
        mem::MarkDirty(melee, kHead);
    }
    else if (g_mode == 2)
    {
        net::Send(MSG_PICK, mem::Host(melee + kRecords + (SharedCss() ? g_myPort * kRecord : 0)), kRecord);
        const bool got = WaitType(m, MSG_MELEE, 300000, true); // answers the host's pings meanwhile
        if (!got || m.type != MSG_MELEE || m.data.size() < kHead || m.data.size() > kHead + 2)
        {
            std::printf("[net] match setup: no rules from the host (offline match; got %d, type %u, %zu bytes, connected %d)\n",
                        int(got), unsigned(m.type), m.data.size(), int(net::Connected()));
            g_ended = true;
            return;
        }
        if (m.data.size() >= kHead + 1) // the host's choice wins: both sides must run the same scheme
            g_delay = std::clamp(int(m.data[kHead]), 0, 8);
        if (m.data.size() >= kHead + 2)
            g_netMode = std::min<int>(m.data[kHead + 1], 2), g_maxAhead = kAheadByMode[g_netMode];
        std::printf("[net] %s, input delay %d (from the host)\n", kModeName[g_netMode], g_delay);
        std::memcpy(mem::Host(melee), m.data.data(), kHead);
        mem::MarkDirty(melee, kHead);
    }
    else
    {
        std::map<int, std::vector<uint8_t>> picks; // port -> record
        while (int(picks.size()) < g_players - 1)
        {
            const bool got = WaitType(m, MSG_PICK, 300000, true);
            if (!got || m.type != MSG_PICK || m.data.size() != kRecord)
            {
                std::printf("[net] match setup: no pick from a joiner (offline match; got %d, type %u, %zu bytes, "
                            "connected %d)\n", int(got), unsigned(m.type), m.data.size(), int(net::Connected()));
                g_ended = true;
                return;
            }
            picks[PortOf(m)] = m.data;
        }
        for (auto& [port, pick] : picks)
        {
        m.data = pick;
        // The pick only (byte 0 slot id, 5/6 colour file/colour): player id (2) and start point (8) stay
        // port 2's. The record was the host's CPU, so make it human (1) and give it controller 2 (7,
        // m_controllerNo, 1-based; a CPU has 0 = none, which left the joiner's fighter standing still).
        uint8_t* r = mem::Host(melee + kRecords + port * kRecord);
        if (SharedCss())
        {
            // Shared CSS: everyone picked on one character select, so each joiner's record must equal ours.
            if (std::memcmp(r, m.data.data(), kRecord))
                std::printf("[net] CSS DIVERGED: P%d's record differs (slot %02X vs ours %02X); the host's wins\n", port + 1, m.data[0], r[0]);
        }
        else
        {
            r[0] = m.data[0], r[5] = m.data[5], r[6] = m.data[6];
            r[1] = 0; // human
            r[7] = uint8_t(port + 1); // controller = port
        }
        }
        // The players' ports are never CPUs: a CPU toggle on the character select (state byte 1) put "CPU" over a
        // player's head and let the AI drive their fighter (2026-11-14). Everyone gets these records.
        for (uint32_t port = 0; port < uint32_t(g_players); ++port)
        {
            uint8_t* rec = mem::Host(melee + kRecords + port * kRecord);
            if (rec[1] == 1) // state: 0 human, 1 CPU (other values = no fighter, left alone)
            {
                std::printf("[net] port %u was set to CPU on the character select: made human\n", port + 1);
                rec[1] = 0;
            }
            if (rec[1] == 0)
                rec[7] = uint8_t(port + 1); // controller = port (1-based)
        }
        mem::MarkDirty(melee, kHead);
        // Input delay: measured now (5 pings to the joiner) unless fixed in Settings / PM_NET_DELAY. About half
        // the round trip in frames, plus one; rollback covers the rest. The joiner takes it from the rules.
        std::vector<double> rtts;
        for (int i = 0; i < 5; ++i)
        {
            const uint32_t t = NowMs();
            net::Send(MSG_PING, &t, 4);
            net::Message pong;
            if (WaitType(pong, MSG_PONG, 2000, false) && pong.type == MSG_PONG && pong.data.size() >= 4)
            {
                uint32_t echo;
                std::memcpy(&echo, pong.data.data(), 4);
                rtts.push_back(double(NowMs() - echo));
            }
        }
        if (!rtts.empty())
        {
            std::sort(rtts.begin(), rtts.end());
            g_rttMs = rtts[rtts.size() / 2];
        }
        // Delay-based must cover the whole one-way trip (plus a frame for jitter); rollback hides the rest.
        if (g_delayWanted < 0)
            g_delay = g_rttMs < 0 ? 3
                    : g_netMode == 1 ? std::clamp(int(std::lround(g_rttMs / 4.0 / 16.68)) + 1, 1, 4)
                                     : std::clamp(int(std::ceil(g_rttMs / 2.0 / 16.68)) + 1, 1, 8);
        std::printf("[net] ping %.0f ms (%zu samples): %s, input delay %d%s\n", g_rttMs, rtts.size(),
                    kModeName[g_netMode], g_delay, g_delayWanted < 0 ? " (auto)" : " (fixed)");
        std::vector<uint8_t> melee2(mem::Host(melee), mem::Host(melee) + kHead);
        melee2.push_back(uint8_t(g_delay));
        melee2.push_back(uint8_t(g_netMode));
        net::Send(MSG_MELEE, melee2.data(), melee2.size());
        g_head.assign(mem::Host(melee), mem::Host(melee) + kHead);
        g_start.ready = false;
        PumpSpectators(); // spectators that connected earlier get the rules now
    }
    g_meleeVisit = PmSceneVisit();
    for (uint32_t i = 0; i < uint32_t(g_players); ++i) // full records in the log (bug reports: who controls which port)
    {
        std::printf("[net] record %u:", i + 1);
        for (uint32_t k = 0; k < kRecord; ++k)
            std::printf("%s%02X", k % 4 ? "" : " ", mem::Host(melee + kRecords + i * kRecord)[k]);
        std::printf("\n");
    }
    std::printf("[net] match setup: stage %u, port 1 slot %u, port 2 slot %u (record 2: slot %02X state %02X index %02X/%02X)\n", mem::Read16(melee + 0x1A),
        mem::Host(melee + kRecords)[0], mem::Host(melee + kRecords + kRecord)[0], mem::Host(melee + kRecords + kRecord)[0], mem::Host(melee + kRecords + kRecord)[1], mem::Host(melee + kRecords + kRecord)[2], mem::Host(melee + kRecords + kRecord)[8]);
    std::fflush(stdout);
}

// Main loop frame start before the session runs: true once the barrier is passed and the state synced.
bool TryBegin(PPCContext& ctx)
{
    PumpSpectators();
    if (g_running || g_ended || !g_meleeVisit)
        return false;
    const int64_t reads = PmReadsInScene("scMelee", g_meleeVisit);
    if (reads < g_startReads)
        return false;
    std::printf("[net] start barrier: pad read %lld, game frame %u\n", (long long)reads,
                mem::Read32(mem::Read32(mem::Read32(0x805A00E0u)) + 4));
    if (const char* dump = std::getenv("PM_NET_DUMP"); dump && std::getenv("PM_NET_DUMP_LITE"))
    {
        // Both memories before the start sync: what each side had loaded by now.
        std::ofstream(std::string(dump) + ".start.mem1", std::ios::binary).write(reinterpret_cast<const char*>(mem::Host(0x80000000u)), 0x1800000);
        std::ofstream(std::string(dump) + ".start.mem2", std::ios::binary).write(reinterpret_cast<const char*>(mem::Host(0x90000000u)), 0x4000000);
    }
    g_running = Begin(ctx);
    if (!g_running)
    {
        std::printf("[net] session failed to start\n");
        g_ended = true;
    }
    return g_running;
}

// Live frame `frame` starts (rollback.cpp): network work; returns the frame to rewind to, or -1.
int64_t BeforeFrame(uint32_t frame)
{
    if (!g_running)
        return -1;
    if (PmReadsInScene("scMelee", g_meleeVisit) < 0 || (g_mode == 3 ? !SpecBeforeFrame(frame) : !net::Connected()))
    {
        std::printf("[net] session ended at frame %u (rollbacks %u, re-simulated frames %u, stalls %u)\n", frame,
            g_rollbacks, g_rolledFrames, g_stalls);
        std::fflush(stdout);
        // Host: frames up to here may still lack a final remote input (up to kMaxAhead). Log them as this
        // instance simulated them (g_used: received or predicted), so spectators reach the same end, then the
        // end marker.
        if (g_mode == 1)
            for (uint32_t f = uint32_t(g_log.size()); f < frame; ++f)
            {
                std::array<Pad, 4> e;
                for (int q = 0; q < 4; ++q)
                    e[q] = q == g_myPort ? (g_local.count(f) ? g_local[f] : Neutral())
                         : q >= g_players ? Unplugged()
                         : g_remote[q].count(f) ? g_remote[q][f] : g_used[q].count(f) ? g_used[q][f] : Neutral();
                g_log.push_back(e);
            }
        g_running = false;
        g_ended = true;
        rollback::SessionStop();
        PumpSpectators();
        if (g_mode == 1)
            for (auto& [w, sent] : g_specLive)
                net::SpecSend(w, MSG_SPEC_END, &frame, 4);
        // Still connected: the session continues with the next match (results -> character select -> stage ->
        // scMelee runs MatchSetup and the full start sync again). Per-match state starts over; the link stays.
        if (g_mode != 3 && net::Connected())
        {
            g_ended = false;
            g_meleeVisit = 0;
            g_local.clear();
            for (int q = 0; q < 4; ++q)
            {
                g_remote[q].clear(), g_used[q].clear(), g_peerChecks[q].clear();
                g_lastRemoteP[q] = -1, g_remoteAdvP[q] = 0, g_lastDifferedP[q] = false;
            }
            g_compared.clear();
            g_myChecks.clear(), g_pending.clear(), g_snaps.clear(), g_finalChecks.clear();
            g_lastDiffered = g_desync = false;
            g_lastFrameAt = {};
            g_localAdv = g_remoteAdv = 0, g_skew = 0;
            g_rollbacks = g_rolledFrames = g_stalls = g_maxRollback = 0;
            ++g_matchNo;
            g_restorePending = true; // at the next character select (results still show this match's fighters)
            std::printf("[net] ready for match %u (same opponent)\n", g_matchNo + 1);
            std::fflush(stdout);
        }
        return -1;
    }
    if (g_mode == 3)
        return -1; // spectator: confirmed inputs only, never a rollback
    {
        const auto t = std::chrono::steady_clock::now();
        if (g_lastFrameAt != std::chrono::steady_clock::time_point{})
        {
            const double ms = std::chrono::duration<double, std::milli>(t - g_lastFrameAt).count();
            g_frameMaxMs = std::max(g_frameMaxMs, ms);
            g_slowFrames += ms > 25.0;
        }
        g_lastFrameAt = t;
    }
    uint32_t wrong = UINT32_MAX;
    net::Message m;
    while (Recv(m, -1))
        wrong = std::min(wrong, Handle(m));
    // Too far ahead of a peer: wait for its inputs (the rewind window is limited).
    while (int64_t(frame) - LastRemote() > g_maxAhead && net::Connected())
    {
        ++g_stalls;
        if (Recv(m, 5000))
            wrong = std::min(wrong, Handle(m));
    }
    CompareChecks();
    // Time sync: how far each side runs past the other's newest input. Equal clocks give equal advantages;
    // the side ahead (skew > 0) delays its next VI retrace a little (at most 3 ms a frame, ~18% slower for a
    // moment) until both run the same frame at the same time.
    if (LastRemote() >= 0)
    {
        // The host runs against its slowest joiner (smallest advantage); a joiner against the host.
        g_remoteAdv = INT32_MAX;
        for (int q = 0; q < g_players; ++q)
            if (Remote(q) && (g_mode == 1 || q == 0))
                g_remoteAdv = std::min(g_remoteAdv, g_remoteAdvP[q]);
        g_localAdv = int(int64_t(frame) - (LastRemote() - g_delay));
        g_skew = g_skew * 0.95 + 0.05 * (g_localAdv - g_remoteAdv) / 2.0;
        if (g_skew > 0.75)
            sched::DelayRetrace(int(std::min(3000.0, (g_skew - 0.5) * 2000.0)));
    }
    if (const uint32_t now = NowMs(); now - g_rbWindowStart >= 2000)
    {
        g_rbPerSec = g_rbWindowCount * 1000.0 / std::max<uint32_t>(1, now - g_rbWindowStart);
        g_rbWindowStart = now, g_rbWindowCount = 0;
    }
    int64_t target = -1;
    if (wrong < frame)
    {
        // Correct every frame from the first wrong one with what is known now (received or re-predicted).
        for (uint32_t f = wrong; f < frame; ++f)
            for (int q = 0; q < g_players; ++q)
                if (Remote(q))
                {
                    const Pad pad = g_remote[q].count(f) ? g_remote[q][f] : Predict(q, f);
                    g_used[q][f] = pad;
                    rollback::PatchPad(f, q, pad.data());
                }
        ++g_rollbacks;
        g_rolledFrames += frame - wrong;
        g_maxRollback = std::max(g_maxRollback, frame - wrong);
        ++g_rbWindowCount;
        if (g_rollbacks <= 10)
            std::printf("[net] rollback at frame %u to %u\n", frame, wrong);
        target = wrong;
    }
    // Checkpoint hashes (AtFrameStart) go out once every remote input before their frame is known and no
    // rewind to an earlier frame is pending (that re-simulation recomputes them).
    for (auto it = g_pending.begin(); it != g_pending.end();)
    {
        if (LastRemote() < int64_t(it->first) - 1 || (target >= 0 && uint32_t(target) < it->first))
            break;
        g_myChecks[it->first] = it->second;
        g_finalChecks[it->first] = it->second;
        std::vector<uint8_t> b;
        Put(b, it->first), Put(b, it->second);
        net::Send(MSG_CHECK, b.data(), b.size());
        it = g_pending.erase(it);
    }
    PumpSpectators();
    if (frame % 600 == 0)
        std::printf("[net] frame %u: newest remote input %lld\n", frame, (long long)LastRemote());
    // Forget what no rewind can reach any more.
    const uint32_t keep = frame > 64 ? frame - 64 : 0;
    g_local.erase(g_local.begin(), g_local.lower_bound(keep));
    for (int q = 0; q < 4; ++q)
    {
        g_used[q].erase(g_used[q].begin(), g_used[q].lower_bound(keep));
        g_remote[q].erase(g_remote[q].begin(), g_remote[q].lower_bound(keep));
    }
    return target;
}

// PADRead of live frame `frame` after the local pads were read: port 1's local input goes out for
// frame + delay; the session ports get this frame's inputs; ports 3-4 stay unplugged.
void OnPads(uint8_t* base, uint32_t status, uint32_t frame)
{
    if (!g_running)
        return;
    if (g_mode == 3)
    {
        auto it = g_spec.find(frame);
        if (it == g_spec.end())
            std::printf("[net] spectator: no input for frame %u\n", frame);
        if (it != g_spec.end())
            std::memcpy(base + status, it->second.data(), 48), mem::MarkDirty(status, 48);
        else
            WritePads(base, status, { Neutral(), Neutral(), Neutral(), Neutral() });
        return;
    }
    Pad local;
    std::memcpy(local.data(), base + status, 12);
    local[10] = 0; // connected
    const uint32_t at = frame + uint32_t(g_delay);
    if (!g_local.count(at))
    {
        g_local[at] = local;
        SendInput(at, local);
    }
    std::array<Pad, 4> pads;
    for (int q = 0; q < g_players; ++q)
        if (q == g_myPort)
            pads[q] = g_local.count(frame) ? g_local[frame] : Neutral();
        else
            pads[q] = g_used[q][frame] = g_remote[q].count(frame) ? g_remote[q][frame] : Predict(q, frame);
    WritePads(base, status, pads);
    static const bool log = std::getenv("PM_NET_PADLOG") != nullptr;
    if (log && frame < 400)
    {
        std::printf("[padlog] %u", frame);
        for (int k = 0; k < 36; ++k)
            std::printf("%s%02X", k % 12 ? "" : " ", base[status + k]);
        std::printf("\n");
    }
}

// Every frame start, live or re-simulated (rollback.cpp): the set's hash at checkpoint frames (kept until final).
void AtFrameStart(uint32_t frame)
{
    if (!g_running || frame % g_checkEvery != 0)
        return;
    {
        const uint64_t h = rollback::SetHash();
        // PM_NET_DUMP=<prefix>: page hashes at each checkpoint to <prefix>.<frame> (diff both sides' files).
        if (const char* d = std::getenv("PM_NET_DUMP"); d && *d)
        {
            // PM_NET_DUMP_LITE=1: no hash files (they cost 100 ms a checkpoint, which can hide a timing bug).
            static const bool lite = std::getenv("PM_NET_DUMP_LITE") != nullptr;
            std::vector<std::pair<uint32_t, uint64_t>> pages;
            rollback::PageHashes(pages, false);
            if (FILE* f = lite ? nullptr : std::fopen((std::string(d) + "." + std::to_string(frame)).c_str(), "w"))
            {
                for (auto& [g, v] : pages)
                    std::fprintf(f, "%08X %016llX\n", g, (unsigned long long)v);
                std::fclose(f);
            }
            // PM_NET_RAWPAGES=<hex page>,...: those pages' raw bytes at every checkpoint (<prefix>.<frame>.pages).
            if (const char* r = std::getenv("PM_NET_RAWPAGES"))
                if (FILE* f = std::fopen((std::string(d) + "." + std::to_string(frame) + ".pages").c_str(), "wb"))
                {
                    for (const char* q = r; *q;)
                    {
                        char* e;
                        const uint32_t g = uint32_t(std::strtoul(q, &e, 16)) & ~0xFFFu;
                        std::fwrite(&g, 4, 1, f);
                        std::fwrite(mem::Host(g), 1, 4096, f);
                        q = *e ? e + 1 : e;
                    }
                    std::fclose(f);
                }
            // Set pages of this checkpoint (bytes outside the set zeroed), written as <prefix>.<frame>.raw if it desyncs.
            auto& sn = g_snaps[frame];
            sn.clear();
            for (auto& [g, v] : pages)
            {
                sn.insert(sn.end(), reinterpret_cast<const uint8_t*>(&g), reinterpret_cast<const uint8_t*>(&g) + 4);
                sn.resize(sn.size() + 4096);
                rollback::MaskedPage(g, sn.data() + sn.size() - 4096);
            }
            // PM_NET_RAW=<frame>: also the raw set pages at that checkpoint (<prefix>.<frame>.raw).
            if (const char* r = std::getenv("PM_NET_RAW"); r && uint32_t(std::atoi(r)) == frame)
                if (FILE* f = std::fopen((std::string(d) + "." + std::to_string(frame) + ".raw").c_str(), "wb"))
                {
                    for (auto& [g, v] : pages)
                    {
                        std::fwrite(&g, 4, 1, f);
                        std::fwrite(mem::Host(g), 1, 4096, f);
                    }
                    std::fclose(f);
                }
        }
        if (g_mode == 3)
        {
            std::vector<uint8_t> b;
            Put(b, frame), Put(b, h);
            net::Send(MSG_CHECK, b.data(), b.size());
        }
        else
            g_pending[frame] = h;
    }
}

bool Running() { return g_running; }

// ---- Shared character select (menu lockstep, docs/design_online.md "Shared character select") ----
// Players: once the session is armed, both games link as the character select starts. Character select and stage
// select then run frame-locked (one pad sample per frame, rollback.cpp menulock) on the same inputs: the host's pad
// is port 1, the joiner's port 2, ports 3-4 unplugged. No rollback: each frame waits for the other side's input
// (sent g_menuDelay frames ahead). Frames count from each scene's start; scenes are tagged by how many lockstep
// scenes this link has run, so loads between scenes may take different times. The host's g_mtRand state goes to
// the joiner as each scene starts. scMelee then runs the usual barrier + start sync (MatchSetup checks the records).
namespace
{
int g_shared = -1;           // PM_NET_CSS=0|1; default on
bool g_menuOn = false;
bool g_bootSync = false;     // started together (PreBoot): every menu from the title on runs in lockstep
bool g_sceneFree = false;    // boot sync: this scene went apart, each side uses its own pad until the next one
std::string g_curScene;
uint32_t g_menuTag = 0;      // lockstep scenes entered since the link
uint32_t g_menuFrame = 0;    // frames run in the current one
int g_menuDelay = 4;
std::map<uint64_t, Pad> g_menuLocal, g_menuRemote[4];
std::map<uint32_t, uint32_t> g_menuLeft; // tag -> frames the peer ran in it before leaving
std::map<uint32_t, uint32_t> g_menuSeed; // tag -> host's RNG state (joiner)
uint64_t MenuKey(uint32_t tag, uint32_t f) { return (uint64_t(tag) << 32) | f; }

void MenuHandle(const net::Message& m)
{
    const uint8_t* p = m.data.data();
    if (m.type == MSG_MENU_INPUT && m.data.size() >= 1 + 8 + 12)
    {
        const int port = Get<uint8_t>(p) & 3;
        const uint32_t tag = Get<uint32_t>(p), f = Get<uint32_t>(p);
        Pad pad;
        std::memcpy(pad.data(), p, 12);
        g_menuRemote[port][MenuKey(tag, f)] = pad;
    }
    else if (m.type == MSG_MENU_LEAVE && m.data.size() >= 1 + 8)
    {
        p += 1; // port
        const uint32_t tag = Get<uint32_t>(p), left = Get<uint32_t>(p);
        // Several players: the first one to leave counts.
        if (auto l = g_menuLeft.find(tag); l == g_menuLeft.end() || left < l->second)
            g_menuLeft[tag] = left;
    }
    else if (m.type == MSG_MENU_START && m.data.size() >= 8)
    {
        const uint32_t tag = Get<uint32_t>(p);
        g_menuSeed[tag] = Get<uint32_t>(p);
    }
    else if (m.type == MSG_PING)
        net::Send(MSG_PONG, m.data.data(), m.data.size());
    else if (m.type != MSG_PONG && m.type != MSG_INPUT && m.type != MSG_CHECK) // inputs/checks: a finished match's
        g_stash.push_back(m);
}

// Next message within `ms` (menu traffic handled); false on timeout or a lost link.
bool MenuPump(int ms)
{
    net::Message m;
    if (!Recv(m, ms, false))
        return false;
    MenuHandle(m);
    return true;
}

bool LockstepScene(const std::string& scene);
void MenuStop(const char* why)
{
    if (!g_menuOn)
        return;
    g_menuOn = false;
    if (why)
    {
        std::printf("[net] shared CSS stopped: %s (tag %u frame %u)\n", why, g_menuTag, g_menuFrame);
        std::fflush(stdout);
        if (g_bootSync)
        {
            // The menus went apart or the link dropped: each side plays its own menus again (the character select
            // re-links if the other player is still connected).
            g_bootSync = false;
            online::Notice(net::Connected() ? "Lost sync with the other player in the menus. Go to the character select to link up again."
                                            : "The other player left. You can keep playing offline.");
        }
    }
    menulock::Set(g_bootSync && LockstepScene(g_curScene));
}

// Boot-synced: every scene runs in lockstep (the strap screen, the boot save prompts, title, menus, results)
// except scMemoryChange (loading; both sides get neutral pads, its length follows the load) and the match (the
// rollback session). Two same-input games enter each scene at the same frame count from its start (2026-11-14).
bool LockstepScene(const std::string& scene);
Clock::time_point g_menuAlive; // last sign of life in the lockstep scene: a frame, its start, or a peer wait ending
} // namespace
bool MenuLockstep() { return g_menuOn; }

// Scheduler (each Pump): a lockstep scene that runs no frame for 3 s is stalled. Guest time is frame time there, so
// a thread that sleeps while no frame runs never wakes: REX scStrap's Syringe/BrawlEx loader sleeps with the main
// thread suspended (joiner hung at scStrap frame 6, 1 of 2 loopback runs, 2026-11-16). Leave the scene's lockstep
// the way a scene that went apart does: MSG_MENU_LEAVE lets the other side free it too, both link up again from the
// next screen, and this side goes back to wall time so the sleep comes due. Waiting for the peer's inputs (MenuPads)
// does not count: it refreshes g_menuAlive when it ends.
void MenuWatch(uint64_t frameSerial)
{
    static uint64_t lastSerial = 0;
    static uint32_t lastTag = 0;
    if (!g_menuOn)
        return;
    const auto now = Clock::now();
    if (frameSerial != lastSerial || g_menuTag != lastTag)
    {
        lastSerial = frameSerial, lastTag = g_menuTag, g_menuAlive = now;
        return;
    }
    if (now - g_menuAlive < std::chrono::seconds(3))
        return;
    std::printf("[net] %s: no frame for 3 s (tag %u frame %u), lockstep again from the next screen\n", g_curScene.c_str(),
                g_menuTag, g_menuFrame);
    std::fflush(stdout);
    std::vector<uint8_t> d;
    Put(d, uint8_t(g_myPort)), Put(d, g_menuTag), Put(d, g_menuFrame);
    net::Send(MSG_MENU_LEAVE, d.data(), d.size());
    if (g_bootSync)
    {
        g_menuOn = false;
        g_sceneFree = true;
        menulock::Set(false); // wall time until the next scene
    }
    else
        MenuStop("no frame for 3 s");
}
namespace
{
bool LockstepScene(const std::string& scene)
{
    if (scene == "scSelctCharacter" || scene == "scSelStage")
        return true;
    return g_bootSync && scene != "scMemoryChange" && scene != "scMelee";
}
} // namespace

bool SharedCss()
{
    Config();
    if (g_shared < 0)
    {
        g_shared = 1; // all builds since 2026-11-14 (vanilla/P+/REX net_test incl. 2 matches in sync)
        if (const char* e = std::getenv("PM_NET_CSS"))
            g_shared = std::atoi(e) != 0;
    }
    return g_shared && g_mode != 0 && g_mode != 3;
}

void MenuScene(const std::string& scene)
{
    if (g_menuOn)
    {
        std::vector<uint8_t> d;
        Put(d, uint8_t(g_myPort)), Put(d, g_menuTag), Put(d, g_menuFrame);
        net::Send(MSG_MENU_LEAVE, d.data(), d.size());
        MenuStop(nullptr);
    }
    g_curScene = scene;
    g_sceneFree = false;
    // Frame-locked time only in lockstep scenes: scMemoryChange / scMelee loading run no pad frames, so frame time
    // stood still there and an OSSleep/alarm wait never woke (host hung at scMelee start, 2026-11-14).
    if (g_bootSync)
        menulock::Set(LockstepScene(scene));
    if (!SharedCss() || g_ended || g_running || !LockstepScene(scene))
        return;
    if (!Link())
    {
        std::printf("[net] shared CSS: no peer\n");
        return;
    }
    ++g_menuTag;
    g_menuFrame = 0;
    g_menuLocal.erase(g_menuLocal.begin(), g_menuLocal.lower_bound(MenuKey(g_menuTag, 0)));
    for (auto& r : g_menuRemote)
        r.erase(r.begin(), r.lower_bound(MenuKey(g_menuTag, 0)));
    if (g_delayWanted >= 0)
        g_menuDelay = std::max(1, g_delayWanted);
    if (g_mode == 1)
    {
        const uint32_t d[2] = { g_menuTag, mem::Read32(0x805A00BCu) }; // g_mtRand state
        net::Send(MSG_MENU_START, d, sizeof d);
    }
    else
    {
        online::SetWaiting("Waiting for the other player...");
        for (int waited = 0; !g_menuSeed.count(g_menuTag) && net::Connected() && waited < 120000; waited += 16)
            if (!MenuPump(16))
                gxbridge::PresentIdle();
        online::SetWaiting(nullptr);
        if (!g_menuSeed.count(g_menuTag))
        {
            std::printf("[net] shared CSS: the host never started %s\n", scene.c_str());
            if (g_bootSync)
            {
                g_bootSync = false;
                menulock::Set(false);
                online::Notice("The other player left. You can keep playing offline.");
            }
            return;
        }
        mem::Write32(0x805A00BCu, g_menuSeed[g_menuTag]);
    }
    g_menuOn = true;
    g_menuAlive = Clock::now();
    menulock::Set(true);
    std::printf("[net] shared CSS: %s lockstep (tag %u, delay %d, you are P%d)\n", scene.c_str(), g_menuTag, g_menuDelay, MyPort() + 1);
    std::fflush(stdout);
}

// PADRead in a lockstep scene (hle/pad.cpp): this frame's pads become (host, joiner, none, none).
void MenuPads(uint8_t* base, uint32_t status)
{
    if (!g_menuOn)
    {
        if (g_bootSync && !g_sceneFree && !g_running && g_curScene != "scMelee")
            WritePads(base, status, { Neutral(), Neutral(), Neutral(), Neutral() });
        return;
    }
    while (MenuPump(0))
        ;
    const uint32_t f = g_menuFrame++;
    Pad local;
    std::memcpy(local.data(), base + status, 12);
    local[10] = 0;
    {
        const uint32_t at = f + uint32_t(g_menuDelay);
        g_menuLocal[MenuKey(g_menuTag, at)] = local;
        std::vector<uint8_t> b;
        Put(b, uint8_t(g_myPort)), Put(b, g_menuTag), Put(b, at);
        b.insert(b.end(), local.begin(), local.end());
        net::Send(MSG_MENU_INPUT, b.data(), b.size());
    }
    std::array<Pad, 4> pads = { Neutral(), Neutral(), Neutral(), Neutral() };
    if (f >= uint32_t(g_menuDelay))
    {
        const auto key = MenuKey(g_menuTag, f);
        pads[g_myPort] = g_menuLocal[key];
        const auto t0 = Clock::now();
        bool waiting = false;
        auto allIn = [&] {
            for (int q = 0; q < g_players; ++q)
                if (Remote(q) && !g_menuRemote[q].count(key))
                    return false;
            return true;
        };
        while (!allIn())
        {
            // The other side left this scene after `left` frames. Same inputs leave at the same frame, so running
            // past that means the two character selects went apart.
            if (auto l = g_menuLeft.find(g_menuTag); l != g_menuLeft.end() && f >= l->second)
            {
                std::printf("[net] CSS DIVERGED: the other side left this scene after %u frames, we are at %u\n", l->second, f);
                // Boot sync: only this scene is lost (each side's own pad until it ends); lockstep starts again with
                // the next scene (both sides count tags the same way). Seen on a first boot's save prompts (they
                // wait on NAND writes); the stage select is harmless anyway (the host's rules and stage reach the
                // joiner at scMelee).
                if (g_bootSync)
                {
                    g_menuOn = false;
                    g_sceneFree = true;
                    std::printf("[net] %s went apart; lockstep again from the next screen\n", g_curScene.c_str());
                    break;
                }
                MenuStop("diverged");
                break;
            }
            if (!net::Connected() || Clock::now() - t0 > std::chrono::seconds(60))
            {
                MenuStop("no input from the other side");
                break;
            }
            if (MenuPump(waiting ? 16 : 50))
                continue;
            if (!waiting)
                online::SetWaiting("Waiting for the other player...");
            waiting = true;
            gxbridge::PresentIdle();
        }
        if (waiting)
            online::SetWaiting(nullptr);
        g_menuAlive = Clock::now(); // a long wait for the peer is not a stall (MenuWatch)
        for (int q = 0; q < g_players; ++q)
            if (Remote(q))
                if (auto it = g_menuRemote[q].find(key); it != g_menuRemote[q].end())
                    pads[q] = it->second;
    }
    WritePads(base, status, pads);
    static const bool padLog = std::getenv("PM_NET_PADLOG") != nullptr;
    if (padLog && f % 20 == 0)
    {
        std::printf("[menupad] tag %u frame %u", g_menuTag, f);
        for (int k = 0; k < 24; ++k)
            std::printf("%s%02X", k % 12 ? "" : " ", base[status + k]);
        std::printf("\n");
    }
    g_menuLocal.erase(g_menuLocal.begin(), g_menuLocal.lower_bound(MenuKey(g_menuTag, f)));
    for (auto& r : g_menuRemote)
        r.erase(r.begin(), r.lower_bound(MenuKey(g_menuTag, f)));
}

// ---- Boot sync (docs/design_online.md "Rooms", step 2) ----
// Players started by a room (PM_NET=host|join when the process starts; PM_NET_BOOTSYNC=0 turns it off): before
// the first guest instruction both games meet, the host sends its save files (autosv0/1.bin: rules, names,
// unlocks change the menus) and the joiner boots from a copy of its own NAND with those files in place
// (logs/nand_online_p<port>; its own save stays untouched). Both then run frame-locked from frame 0, and every menu from
// the title on runs in lockstep (MenuScene / MenuPads), like the character select.
namespace
{
Clock::time_point g_bootDeadline;
void BootIdle()
{
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
    if (Clock::now() > g_bootDeadline)
        net::AbortWait();
}
const char* const kSaveFiles[] = { "autosv0.bin", "autosv1.bin" };
} // namespace

void PreBoot(const std::filesystem::path& root)
{
    namespace fs = std::filesystem;
    Config();
    if (g_mode != 1 && g_mode != 2)
        return;
    if (const char* e = std::getenv("PM_NET_BOOTSYNC"); e && std::atoi(e) == 0)
        return;
    std::printf("[net] boot sync: waiting for the other player\n");
    std::fflush(stdout);
    g_bootDeadline = Clock::now() + std::chrono::seconds(90);
    if (!(g_mode == 1 ? net::Listen(Port(), BootIdle, g_players - 1) : net::Connect(PeerAddr(), Port(), BootIdle)) || !Hello())
    {
        std::printf("[net] boot sync: the other player did not arrive; starting alone (the character select links later)\n");
        return;
    }
    const char* nd = std::getenv("PM_NAND_DIR");
    const fs::path nand = nd ? fs::path(nd) : root / "nand";
    if (g_mode == 1)
    {
        std::vector<uint8_t> b;
        for (const char* name : kSaveFiles)
        {
            std::vector<char> data;
            if (std::ifstream f(nand / name, std::ios::binary); f)
                data.assign(std::istreambuf_iterator<char>(f), {});
            Put(b, uint32_t(data.size()));
            b.insert(b.end(), data.begin(), data.end());
        }
        net::Send(MSG_BOOT, b.data(), b.size());
    }
    else
    {
        net::Message m;
        bool got = false;
        for (auto end = Clock::now() + std::chrono::seconds(30); !got && Clock::now() < end && net::Connected();)
            if (net::Wait(m, 100))
                got = m.type == MSG_BOOT;
        if (!got)
        {
            std::printf("[net] boot sync: no save from the host; starting alone\n");
            net::Close();
            return;
        }
        // One folder per player port: two joiners on one PC (tests) must not share a save folder.
        const fs::path tmp = root / "logs" / ("nand_online_p" + std::to_string(g_myPort + 1));
        std::error_code ec;
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp, ec);
        fs::copy(nand, tmp, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        const uint8_t* p = m.data.data();
        const uint8_t* end = p + m.data.size();
        for (const char* name : kSaveFiles)
        {
            if (end - p < 4)
                break;
            const uint32_t n = Get<uint32_t>(p);
            if (uint32_t(end - p) < n)
                break;
            if (n)
                std::ofstream(tmp / name, std::ios::binary).write(reinterpret_cast<const char*>(p), n);
            else
                fs::remove(tmp / name, ec); // the host has no save: neither do we (first-boot menus)
            p += n;
        }
#ifdef _WIN32
        _putenv_s("PM_NAND_DIR", tmp.string().c_str());
#else
        setenv("PM_NAND_DIR", tmp.string().c_str(), 1);
#endif
    }
    g_bootSync = true; // frame-locked time starts with the first lockstep scene (MenuScene), not here: boot code
                       // that waits on a timer before any frame runs never woke (P+ hung at boot)
    std::printf("[net] boot sync: linked, both start now (you are P%d; the host's save is used)\n", MyPort() + 1);
    std::fflush(stdout);
}
} // namespace session
