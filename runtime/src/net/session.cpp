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
#include "ppc_recomp_shared.h"
#include "transport.h"
#include "../memory.h"
#include <algorithm>
#include <chrono>
#include <thread>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <vector>

extern "C" uint64_t PpcGuestTimebase();
namespace gxbridge { void Submit(); void PresentIdle(); }
namespace online { void SetWaiting(const char* text); }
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
}

namespace session
{
namespace
{
enum : uint8_t { MSG_HASHES = 1, MSG_STATE = 2, MSG_INPUT = 3, MSG_CHECK = 4, MSG_PICK = 5, MSG_MELEE = 6 };
constexpr int kMaxAhead = 8;        // frames the local side may run past the last remote input
uint32_t g_checkEvery = 120;     // PM_NET_CHECK_EVERY
using Pad = std::array<uint8_t, 12>;

int g_mode = 0;                     // 0 off, 1 host, 2 join
int g_delay = 2;
int64_t g_startReads = 120;
bool g_running = false, g_ended = false;
std::map<uint32_t, Pad> g_local;    // my input per frame (already delayed)
std::map<uint32_t, Pad> g_remote;   // received inputs per frame
std::map<uint32_t, Pad> g_used;     // what the remote port got per frame (received or predicted)
int64_t g_lastRemote = -1;          // newest frame with a received input
std::map<uint32_t, uint64_t> g_myChecks, g_peerChecks, g_pending; // g_pending: hashed, not yet final
std::map<uint32_t, std::vector<uint8_t>> g_snaps; // PM_NET_DUMP: raw set (guest, page) per checkpoint until compared
uint32_t g_rollbacks = 0, g_rolledFrames = 0, g_stalls = 0;
uint32_t g_meleeVisit = 0;          // the scMelee visit MatchSetup ran on: the session runs in that one
bool g_lastDiffered = false;             // the previous checkpoint differed (CompareChecks)

Pad Neutral()
{
    Pad p{};
    p[0] = 0x00, p[1] = 0x80; // buttons: USE_ORIGIN only; analog centred; err 0 (connected)
    return p;
}

int MyPort() { return g_mode == 1 ? 0 : 1; }
int OtherPort() { return g_mode == 1 ? 1 : 0; }

void Config()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    const char* m = std::getenv("PM_NET");
    g_mode = !m ? 0 : !std::strcmp(m, "host") ? 1 : !std::strcmp(m, "join") ? 2 : 0;
    if (const char* e = std::getenv("PM_NET_DELAY"))
        g_delay = std::clamp(std::atoi(e), 0, 6);
    if (const char* e = std::getenv("PM_NET_CHECK_EVERY"))
        g_checkEvery = uint32_t(std::max(1, std::atoi(e)));
    if (const char* e = std::getenv("PM_NET_START"))
        g_startReads = std::atoll(e);
}

uint16_t Port()
{
    const char* e = std::getenv("PM_NET_PORT");
    return uint16_t(e ? std::atoi(e) : 28100);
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
    std::vector<uint8_t> b;
    Put(b, frame);
    b.insert(b.end(), pad.begin(), pad.end());
    net::Send(MSG_INPUT, b.data(), b.size());
}

// Handles one message; returns the earliest frame whose prediction was wrong (or UINT32_MAX).
uint32_t Handle(const net::Message& m)
{
    const uint8_t* p = m.data.data();
    if (m.type == MSG_INPUT && m.data.size() >= 16)
    {
        const uint32_t f = Get<uint32_t>(p);
        Pad pad;
        std::memcpy(pad.data(), p, 12);
        g_remote[f] = pad;
        g_lastRemote = std::max<int64_t>(g_lastRemote, f);
        if (auto u = g_used.find(f); u != g_used.end() && u->second != pad)
            return f;
    }
    else if (m.type == MSG_CHECK && m.data.size() >= 12)
    {
        const uint32_t f = Get<uint32_t>(p);
        g_peerChecks[f] = Get<uint64_t>(p);
    }
    return UINT32_MAX;
}

void CompareChecks()
{
    for (auto it = g_peerChecks.begin(); it != g_peerChecks.end();)
    {
        if (auto mine = g_myChecks.find(it->first); mine != g_myChecks.end())
        {
            // One differing checkpoint alone is not a desync: dead scratch (a struct copy with stale stack
            // bytes, e.g. Tmp 8105DBCC) can differ for a frame and is rewritten before any read. Diverged
            // game state stays different, so two checkpoints in a row = DESYNC.
            const bool differs = mine->second != it->second;
            if (differs)
            {
                std::printf("[net] %s at frame %u (%016llX here, %016llX there)\n", g_lastDiffered ? "DESYNC" : "checkpoint differs",
                    it->first, (unsigned long long)mine->second, (unsigned long long)it->second);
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
            g_lastDiffered = differs;
            if (!differs)
                std::printf("[net] frame %u in sync (rollbacks %u, re-simulated frames %u, stalls %u)\n", it->first,
                    g_rollbacks, g_rolledFrames, g_stalls);
            std::fflush(stdout);
            g_snaps.erase(g_snaps.begin(), g_snaps.upper_bound(it->first));
            g_myChecks.erase(mine);
            it = g_peerChecks.erase(it);
        }
        else
            ++it;
    }
}

Pad Predict(uint32_t frame)
{
    auto it = g_remote.upper_bound(frame);
    if (it == g_remote.begin())
        return Neutral();
    return std::prev(it)->second;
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
    const bool ok = g_mode == 1 ? net::Listen(Port(), idle)
                                : net::Connect(std::getenv("PM_NET_ADDR") ? std::getenv("PM_NET_ADDR") : "127.0.0.1", Port(), idle);
    online::SetWaiting(nullptr);
    return ok;
}

bool Begin(PPCContext& ctx)
{
    if (!Link())
        return false;
    std::vector<std::pair<uint32_t, uint64_t>> mine;
    rollback::PageHashes(mine, true);
    net::Message m;
    if (g_mode == 2)
    {
        std::vector<uint8_t> b;
        for (auto& [g, h] : mine)
            Put(b, g), Put(b, h);
        net::Send(MSG_HASHES, b.data(), b.size());
        if (!net::Wait(m, 120000) || m.type != MSG_STATE)
            return false;
        const uint8_t* p = m.data.data();
        const uint64_t tb = Get<uint64_t>(p);
        const uint32_t retrace = Get<uint32_t>(p);
        std::memcpy(&ctx, p, sizeof(PPCContext));
        p += sizeof(PPCContext);
        const uint32_t n = Get<uint32_t>(p);
        gxbridge::Submit(); // pending GX commands reference display lists the host's pages replace
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t g = Get<uint32_t>(p);
            rollback::ApplyPage(g, p);
            p += 4096;
        }
        timebase::SetBase(tb, 0);
        timebase::SetGuestRetraceCount(retrace);
        std::printf("[net] state from the host: %u pages\n", n);
    }
    else
    {
        if (!net::Wait(m, 120000) || m.type != MSG_HASHES)
            return false;
        std::map<uint32_t, uint64_t> theirs;
        for (const uint8_t* p = m.data.data(); p + 12 <= m.data.data() + m.data.size();)
        {
            const uint32_t g = Get<uint32_t>(p);
            theirs[g] = Get<uint64_t>(p);
        }
        const uint64_t tb = PpcGuestTimebase();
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
        net::Send(MSG_STATE, b.data(), b.size());
        timebase::SetBase(tb, 0);
        std::printf("[net] state to the joiner: %zu of %zu pages differ\n", send.size(), mine.size());
    }
    rollback::SessionStart();
    for (int f = 0; f < g_delay; ++f)
    {
        g_local[uint32_t(f)] = Neutral();
        SendInput(uint32_t(f), Neutral());
    }
    g_lastDiffered = false;
    std::printf("[net] session started (%s, port %d, input delay %d)\n", g_mode == 1 ? "host" : "join", MyPort() + 1, g_delay);
    std::fflush(stdout);
    return true;
}
} // namespace

// The in-game Online menu (net/online_overlay.cpp) got GO from its Steam lobby: run a session as host (1) or
// joiner (2) from the next scMelee, like PM_NET=host|join.
void Arm(int mode)
{
    Config();
    g_mode = mode;
    g_ended = false;
}

bool Enabled()
{
    Config();
    return g_mode != 0 && !g_ended;
}

// net::Wait that keeps the window alive (frames with the overlay's waiting line) while the other player is
// still on their CSS / stage select.
bool WaitPresenting(net::Message& m, int timeoutMs)
{
    online::SetWaiting("Waiting for the other player...");
    bool got = false;
    for (int waited = 0; waited < timeoutMs && net::Connected(); waited += 16)
    {
        if (net::Wait(m, 16))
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
void MatchSetup()
{
    Config();
    if (g_mode == 0 || g_ended || g_running)
        return;
    constexpr uint32_t kRecords = 0x98, kRecord = 0x5C, kHead = kRecords + 4 * kRecord;
    const uint32_t gg = mem::Read32(0x805A00E0), melee = gg ? mem::Read32(gg + 8) : 0;
    if (!melee || !Link())
    {
        std::printf("[net] match setup failed (no peer)\n");
        return;
    }
    const uint32_t sel = mem::Read32(gg + 0x10); // gmSelCharData: copy of the records at +0xB8
    net::Message m;
    if (g_mode == 2)
    {
        net::Send(MSG_PICK, mem::Host(melee + kRecords), kRecord);
        if (!WaitPresenting(m, 300000) || m.type != MSG_MELEE || m.data.size() != kHead)
        {
            std::printf("[net] match setup: no rules from the host (offline match)\n");
            g_ended = true;
            return;
        }
        std::memcpy(mem::Host(melee), m.data.data(), kHead);
        mem::MarkDirty(melee, kHead);
    }
    else
    {
        if (!WaitPresenting(m, 300000) || m.type != MSG_PICK || m.data.size() != kRecord)
        {
            std::printf("[net] match setup: no pick from the joiner (offline match)\n");
            g_ended = true;
            return;
        }
        // The pick only (byte 0 slot id, 5/6 costume): the record's own player index (bytes 2 and 8) stays 1.
        uint8_t* r = mem::Host(melee + kRecords + kRecord);
        r[0] = m.data[0], r[5] = m.data[5], r[6] = m.data[6];
        r[1] = 0; // human
        mem::MarkDirty(melee, kHead);
        net::Send(MSG_MELEE, mem::Host(melee), kHead);
    }
    if (sel)
    {
        for (uint32_t i = 0; i < 4; ++i)
            std::memcpy(mem::Host(sel + 0xB8 + i * kRecord), mem::Host(melee + kRecords + i * kRecord), kRecord);
        mem::MarkDirty(sel + 0xB8, 4 * kRecord);
    }
    g_meleeVisit = PmSceneVisit();
    std::printf("[net] match setup: stage %u, port 1 slot %u, port 2 slot %u (record 2: slot %02X state %02X index %02X/%02X)\n", mem::Read16(melee + 0x1A),
        mem::Host(melee + kRecords)[0], mem::Host(melee + kRecords + kRecord)[0], mem::Host(melee + kRecords + kRecord)[0], mem::Host(melee + kRecords + kRecord)[1], mem::Host(melee + kRecords + kRecord)[2], mem::Host(melee + kRecords + kRecord)[8]);
    std::fflush(stdout);
}

// Main loop frame start before the session runs: true once the barrier is passed and the state synced.
bool TryBegin(PPCContext& ctx)
{
    if (g_running || g_ended || !g_meleeVisit || PmReadsInScene("scMelee", g_meleeVisit) < g_startReads)
        return false;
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
    if (PmReadsInScene("scMelee", g_meleeVisit) < 0 || !net::Connected())
    {
        std::printf("[net] session ended at frame %u (rollbacks %u, re-simulated frames %u, stalls %u)\n", frame,
            g_rollbacks, g_rolledFrames, g_stalls);
        std::fflush(stdout);
        g_running = false;
        g_ended = true;
        rollback::SessionStop();
        return -1;
    }
    uint32_t wrong = UINT32_MAX;
    net::Message m;
    while (net::Poll(m))
        wrong = std::min(wrong, Handle(m));
    // Too far ahead of the peer: wait for its inputs (the rewind window is limited).
    while (int64_t(frame) - g_lastRemote > kMaxAhead && net::Connected())
    {
        ++g_stalls;
        if (net::Wait(m, 5000))
            wrong = std::min(wrong, Handle(m));
    }
    CompareChecks();
    int64_t target = -1;
    if (wrong < frame)
    {
        // Correct every frame from the first wrong one with what is known now (received or re-predicted).
        for (uint32_t f = wrong; f < frame; ++f)
        {
            const Pad pad = g_remote.count(f) ? g_remote[f] : Predict(f);
            g_used[f] = pad;
            rollback::PatchPad(f, OtherPort(), pad.data());
        }
        ++g_rollbacks;
        g_rolledFrames += frame - wrong;
        if (g_rollbacks <= 10)
            std::printf("[net] rollback at frame %u to %u\n", frame, wrong);
        target = wrong;
    }
    // Checkpoint hashes (AtFrameStart) go out once every remote input before their frame is known and no
    // rewind to an earlier frame is pending (that re-simulation recomputes them).
    for (auto it = g_pending.begin(); it != g_pending.end();)
    {
        if (g_lastRemote < int64_t(it->first) - 1 || (target >= 0 && uint32_t(target) < it->first))
            break;
        g_myChecks[it->first] = it->second;
        std::vector<uint8_t> b;
        Put(b, it->first), Put(b, it->second);
        net::Send(MSG_CHECK, b.data(), b.size());
        it = g_pending.erase(it);
    }
    if (frame % 600 == 0)
        std::printf("[net] frame %u: newest remote input %lld\n", frame, (long long)g_lastRemote);
    // Forget what no rewind can reach any more.
    const uint32_t keep = frame > 64 ? frame - 64 : 0;
    g_used.erase(g_used.begin(), g_used.lower_bound(keep));
    g_local.erase(g_local.begin(), g_local.lower_bound(keep));
    g_remote.erase(g_remote.begin(), g_remote.lower_bound(keep));
    return target;
}

// PADRead of live frame `frame` after the local pads were read: port 1's local input goes out for
// frame + delay; the session ports get this frame's inputs; ports 3-4 stay unplugged.
void OnPads(uint8_t* base, uint32_t status, uint32_t frame)
{
    if (!g_running)
        return;
    Pad local;
    std::memcpy(local.data(), base + status, 12);
    local[10] = 0; // connected
    const uint32_t at = frame + uint32_t(g_delay);
    if (!g_local.count(at))
    {
        g_local[at] = local;
        SendInput(at, local);
    }
    const Pad mine = g_local.count(frame) ? g_local[frame] : Neutral();
    const Pad other = g_remote.count(frame) ? g_remote[frame] : Predict(frame);
    g_used[frame] = other;
    mem::MarkDirty(status, 48);
    std::memset(base + status, 0, 48);
    std::memcpy(base + status + 12 * MyPort(), mine.data(), 12);
    std::memcpy(base + status + 12 * OtherPort(), other.data(), 12);
    for (int port = 2; port < 4; ++port)
        base[status + 12 * port + 10] = 0xFF; // PAD_ERR_NO_CONTROLLER
    static const bool log = std::getenv("PM_NET_PADLOG") != nullptr;
    if (log && frame < 400)
    {
        std::printf("[padlog] %u", frame);
        for (int k = 0; k < 24; ++k)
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
            std::vector<std::pair<uint32_t, uint64_t>> pages;
            rollback::PageHashes(pages, false);
            if (FILE* f = std::fopen((std::string(d) + "." + std::to_string(frame)).c_str(), "w"))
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
        g_pending[frame] = h;
    }
}

bool Running() { return g_running; }
} // namespace session
