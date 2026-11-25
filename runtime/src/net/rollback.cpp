// Rollback netplay core (docs/design_online.md, phase 1). Every guest store marks its 4 KB physical
// page in g_ppcDirtyPages (ppc_context.h: PPC_DIRTY, PpcZero); this file keeps the undo log.
//
// Frame = one pass of the gfApplication main loop; its start is gfPadSystem::updateSystem called from
// the loop (LR 800171D0). At each frame start the pages written during the previous frame go into that
// frame's undo record (their content at its start, from the shadow copy) and the shadow takes their new
// content. Rewind to frame F = put the undo records back, newest first. Re-simulation is the game's own
// loop running frames F.. again; PADRead returns the recorded pads (OnPadRead).
//
// Rewind set = an allowlist (like Brawl Online gp-v29, docs/design_online.md): the named gfHeapManager
// heaps, REL .data/.bss at their homes, and learned DOL / main-stack ranges, minus a few words owned by GX/VI
// callbacks. OS/SDK state (alarms, threads, queues) is never in it: partly rewinding a linked structure that
// interrupt work also changes corrupts it. 32-byte granules; restore and compare use the same mask.
//
// PM_RB_SYNCTEST=<n> (1..15): from frame PM_RB_FROM (default 1200) every PM_RB_EVERY (30) frames, rewind n
// frames, run them again with the same pads, and compare every page written in the window with its
// content before the rewind. "[rb]" lines: the window and the pages that differ (first offset, bytes).
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../memory.h"
#include "../scheduler.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <vector>


namespace gxbridge { void Submit(); }
namespace audio { void RunFrame(); uint32_t TicksForFrame(uint32_t f); extern bool mute; }
namespace timebase { extern bool g_inInterrupt; }
namespace session { bool Enabled(); bool TryBegin(PPCContext& ctx); int64_t BeforeFrame(uint32_t frame); void AtFrameStart(uint32_t frame); }
namespace timebase { void EndFrameMode(); uint64_t ThreadReads(uint32_t thread); void SetFrame(uint32_t frame); uint32_t GuestRetraceCount(); void SetGuestRetraceCount(uint32_t value); }

void ForEachRelDataSection(void (*fn)(uint32_t home, uint32_t size)); // hle/os_module.cpp
int64_t PmReadsInScene(const char* scene, uint32_t visit);                // hle/pad.cpp

namespace rollback
{
namespace
{
constexpr uint32_t kPageShift = 12, kPage = 1u << kPageShift;
constexpr uint32_t kMem1 = 0x01800000u, kMem2 = 0x04000000u;
constexpr uint32_t kHomesPhys = mem::HOMES_BASE & 0x3FFFFFFFu, kHomes = mem::HOMES_SIZE; // pre-linked RELs
constexpr uint32_t kShadowSize = kMem1 + kHomes + kMem2;
constexpr uint32_t kGranuleShift = 5;
constexpr size_t kMaxFrames = 16;

// Guest address -> shadow offset (MEM1, REL homes, MEM2; cached and uncached mirrors alike).
bool ShadowOfs(uint32_t guest, uint32_t& ofs)
{
    const uint32_t phys = guest & 0x3FFFFFFFu;
    if (phys < kMem1)
        ofs = phys;
    else if (phys >= kHomesPhys && phys < kHomesPhys + kHomes)
        ofs = kMem1 + (phys - kHomesPhys);
    else if (phys >= 0x10000000u && phys < 0x10000000u + kMem2)
        ofs = kMem1 + kHomes + (phys - 0x10000000u);
    else
        return false;
    return true;
}

// Physical page index (dirty map) <-> shadow offset / guest address.
bool PageInfo(uint32_t index, uint32_t& shadowOfs, uint32_t& guest)
{
    guest = 0x80000000u + (index << kPageShift);
    return ShadowOfs(guest, shadowOfs);
}

// ---- The rewind set ----
std::vector<uint8_t> g_set(kShadowSize >> kGranuleShift); // 1 = granule is rewound and compared
std::vector<uint8_t> g_pageInSet(0x40000);                 // any granule of the page in the set

void Mark(uint32_t guest, uint32_t size, uint8_t value)
{
    for (uint32_t a = guest & ~31u; a < guest + size; a += 32)
        if (uint32_t ofs; ShadowOfs(a, ofs))
            g_set[ofs >> kGranuleShift] = value;
}

// gfHeapManager heaps by name (createHeap hook below): [heap object, its end at +8).
std::map<std::string, std::pair<uint32_t, uint32_t>> g_heaps;
const char* const kHeaps[] = { "System", "Effect", "Fighter1Instance", "Fighter2Instance", "Fighter3Instance",
    "Fighter4Instance", "FighterTechqniq", "StageInstance", "ItemInstance", "WeaponInstance", "EnemyInstance", "Physics",
    "InfoInstance", "GameGlobal", "GlobalMode", "FighterEffect", "Fighter1Resoruce", "Fighter2Resoruce",
    "Fighter3Resoruce", "Fighter4Resoruce", "Fighter1Resoruce2", "Fighter2Resoruce2", "Fighter3Resoruce2",
    "Fighter4Resoruce2", "StageResoruce", "IteamResource", "PokemonResource", "AssistFigureResource",
    "ItemExtraResource", "WiiPad", "Replay", "Tmp", "MenuInstance", "OverlayFighter1", "OverlayFighter2",
    "OverlayFighter3", "OverlayFighter4", "FighterKirbyResource1", "FighterKirbyResource2", "FighterKirbyResource3",
    "CommonResource", "System FW", "Sound" }; // System FW (whole): gfPadSystem queue + bookkeeping, file IO, tasks, camera
// Sound (2026-11-12, frame-locked AX in RunSoundFrame): the Sound heap minus every guest thread's OSThread and stack
// (BuildSet walks the thread list: the nw4r sound and task threads live there), plus the DOL objects a sound frame
// changes (PM_RB_SOUNDPAGES granule log, vanilla match): AX state 80497F00, 8049ED60, nw4r sound object 804C2340,
// sound thread message queue 804D8FD8 (after its OSThread 804D8CC0) + stream DVD staging buffer 804D9060 (0x4020),
// task thread queues 804DD080, DSP/AX buffers
// 804E4960-804E8940 (aux A buffers 804E4960 are read but never written in a match: found by peer diff), AX .sbss 805A0A20-805A0B40, AX voice priority stacks 804E4840-804E4960 (__AXRemoveFromStack),
// 804C1C80, 8059E960 (all written every sound frame). Left out: OS words, 805A08C0-805A08D8 (also rewritten in every
// VI wait: wall clock), __DVDThreadQueue.

struct Range { uint32_t addr, size; };
// Every OSAlarm seen (OSCreateAlarm / OSSetAlarm hooks) with the session frame it was first seen in (UINT32_MAX =
// outside a session). Both sides must leave the same alarms out of the set or their checksums cover different
// bytes: an alarm only one side saw (menus run apart, a mispredicted frame) made match 2 "DESYNC" from frame 0
// with equal memory (2026-11-13). So a heap created over an alarm drops it (dead object) and a rewind drops the
// alarms first seen in the undone frames (a replay that sets them again adds them back).
struct SeenAlarm { uint32_t addr, frame; };
std::vector<SeenAlarm> g_alarms;
// Learned DOL / main-thread ranges (facts from Brawl Online gp-v29; vanilla RSBE01 addresses).
const Range kAdd[] = {
    { 0x805A00B8, 0x8 }, { 0x805A0420, 0x8 }, { 0x8059FF58, 0x4 }, { 0x804977B4, 0xC }, // RNGs, PRNG log
    { 0x80494F20, 0x40 }, { 0x80494FA0, 0x20 }, { 0x8049E020, 0x40 }, { 0x8049EDE0, 0x60 }, { 0x804A3DE0, 0x60 },
    { 0x804A3E60, 0x20 }, { 0x804A3EC0, 0x40 }, { 0x804A3F20, 0x20 }, { 0x804A3F60, 0x20 }, { 0x804A3FE0, 0x20 },
    { 0x804A4580, 0x40 }, { 0x804A4680, 0x20 }, { 0x804A56C0, 0x20 }, { 0x804A5700, 0x20 }, { 0x804A5740, 0x20 },
    { 0x804A7F40, 0x40 }, { 0x804A9A80, 0xB20 }, { 0x804AA640, 0x40 }, { 0x804AA6E0, 0x40 }, { 0x804AA740, 0x2E0 },
    { 0x804ADB20, 0x140 }, { 0x804ADC80, 0x100 }, { 0x804AFA80, 0x20 },                     // DOL data writes
    { 0x805BAF04, 0x700 }, { 0x805BB608, 0x238 }, { 0x805BBFC0, 0x100 },                    // gfPadSystem
    { 0x805A0000, 0x40 }, { 0x805A0100, 0x80 }, { 0x805A0280, 0x80 }, { 0x805A0340, 0x40 }, { 0x805A03C0, 0x40 },
    { 0x8059C480, 0x40 }, { 0x8059E900, 0x40 }, { 0x8059C668, 0x8 }, { 0x8059C428, 0x4 }, // .sbss/.sdata globals; TaskIdCounter + gUnk8059c66c (task ids 0x8000000N), fn_80010D5C id counter
    { 0x805B8A00, 0x140 }, { 0x805B6200, 0x200 }, { 0x805B4EF0, 0x270 },                    // tasks, main loop frame (from the frame-start sp; gp-v29 starts at 805B4E80)
    { 0x805B6D20, 0x740 }, { 0x804953B0, 0x20 }, { 0x805A0080, 0x8 }, { 0x8059C690, 0x8 },  // camera, slow
    { 0x8049E570, 0x30 }, { 0x8049EE40, 0x20 }, { 0x805B69E0, 0x280 }, { 0x8049DEDC, 0xC }, // collision, quake
    { 0x805BF860, 0x5760 }, { 0x805CA1C0, 0xA0 }, { 0x805BB860, 0x20 },                     // file IO, archives
    { 0x80494E00, 0x3C0 }, { 0x805B7480, 0x1E0 }, { 0x8049EDD8, 0x5068 }, { 0x804A3E70, 0x20 }, // render, ef
    { 0x800030C8, 0x8 }, { 0x805BC0C0, 0x3C8 },                                             // modules
    { 0x805A01C0, 0x20 },                                                                   // sound handle id counter 805A01D4 (granule)
    { 0x80497F00, 0x5D00 }, { 0x8049ED60, 0x20 }, { 0x804C2340, 0x16970 }, { 0x804D8FD8, 0x40A8 }, // sound (above kHeaps)
    { 0x804DD080, 0xA0 }, { 0x804E4960, 0x3200 }, { 0x804E7AE0, 0xE60 }, { 0x805A0A20, 0x120 }, // + AX .sbss
    { 0x804C1C80, 0x80 }, { 0x804E4840, 0x120 }, { 0x8059E960, 0x20 },  // AX voice stacks etc.
#ifdef PM_PPLUS
    { 0x807824D4, 0x4 }, { 0x935F0000, 0x2000 }, { 0x805A7400, 0x2000 }, { 0x80584080, 0x20 }, { 0x80588000, 0x4C0 },
#endif
};
// Out of the set: nw4r::ef draw strategies, GX FIFO ring tail, a stack word, gfFrameBuffer slot bookkeeping.
// Word-exact exclusions inside set granules, owned by VI/render pacing (kept through a rewind, never compared):
// gfApplication's retrace count (VI post-retrace callback), gfFrameBuffer time stamps (+0x40..+0x77).
// Kept through a rewind and left out of hashes. 8062314C (System heap, vanilla): a sound value (r4 0x2C2) that
// sora_melee fn_27_110540 copies from the Sound heap (out of the set, differs per instance), 2026-11-12.
// REX (2026-11-12): its neighbours are the only diffs at its DESYNCs too (80623148 0001931C vs 0001920F,
// 80623150 0000FC0F vs 0000F017): a 4-word array of sound handle ids (counter << 8 | slot) from the Sound
// heap's id counter, which re-simulated frames advance. Whole array, all builds, until the sound heaps step.
// 935F0938 (P+ code variables, seen in REX: 0001711F vs 0001771E): another handle id of that form.
// Sound handle ids: playSE (sndSystem::playSE 800742B0) returns lbl_805A01D4 (+0x100 per start, masked
// 0x7FFFFF00) + the voice slot. 805A01D4 is in the set (granule 805A01C0); the granule's other sound words keep
// their live value. PM_RB_SOUND_EXCL=0 drops the handle-id exclusions below (to test the counter fix).
const Range kExcludeWords[] = { { 0x805B5014, 0x4 }, { 0x805B5070, 0x38 } };
const Range kSoundIdWords[] = { { 0x80623148, 0x10 },
#ifdef PM_PPLUS
    { 0x935F0938, 0x4 },
#endif
};
const std::vector<Range> g_excludeWords = [] {
    std::vector<Range> v(std::begin(kExcludeWords), std::end(kExcludeWords));
    // Sound state is in the set since the frame-locked sound step; PM_RB_SOUND_EXCL=1 brings these back (diagnostic).
    const char* e = std::getenv("PM_RB_SOUND_EXCL");
    if (e && std::atoi(e) != 0)
        v.insert(v.end(), std::begin(kSoundIdWords), std::end(kSoundIdWords));
    return v;
}();
const Range kExclude[] = { { 0x804A3E90, 0x578 }, { 0x80611F40, 0x20 }, { 0x805B7660, 0x20 }, { 0x805B5034, 0x20 },
    { 0x805BACC0, 0x40 }, { 0x805B85E0, 0x40 } }; // OSAlarms in System FW (pad alarm, a sleep alarm): queue links

// Session start sync only: every other named heap too (resource heaps hold data that set objects point into,
// e.g. InfoResource), except heaps owned by the OS, sound, GX and the network library.
const char* const kNotSynced[] = { "Thread", "RenderFifo", "Network", "CopyFB" };

void BuildSet(bool startSync = false)
{
    std::fill(g_set.begin(), g_set.end(), 0);
    int heaps = 0;
    for (const char* name : kHeaps)
        if (auto it = g_heaps.find(name); it != g_heaps.end())
        {
            Mark(it->second.first, it->second.second - it->second.first, 1);
            ++heaps;
        }
    if (startSync)
        for (const auto& [name, r] : g_heaps)
            if (std::none_of(std::begin(kNotSynced), std::end(kNotSynced), [&](const char* n) { return name == n; }))
                Mark(r.first, r.second - r.first, 1);
    ForEachRelDataSection([](uint32_t home, uint32_t size) { Mark(home, size, 1); });
    for (const Range& r : kAdd)
        Mark(r.addr, r.size, 1);
    for (const Range& r : kExclude)
        Mark(r.addr, r.size, 0);
    if (startSync)
        Mark(0x804A3E90, 0x578, 1); // nw4r::ef draw strategies: emitter lists into the synced Effect heap
    for (const SeenAlarm& a : g_alarms)
        Mark(a.addr, 0x30, 0); // OSAlarm: handler, tag, fire, prev, next, period, start
    // Every other guest thread's OSThread and stack (OS active queue 800000DC, nextActive +0x2FC; stackBase +0x304,
    // stackEnd +0x308): thread state is never rewound. The main thread's frame lives in kAdd (805B4EF0).
    for (uint32_t t = mem::Read32(0x800000DCu), n = 0; t && n < 64; t = mem::Read32(t + 0x2FC), ++n)
        if (t != 0x804DD558u) // DefaultThread (main)
        {
            Mark(t, 0x318, 0);
            const uint32_t hi = mem::Read32(t + 0x304), lo = mem::Read32(t + 0x308);
            if (lo < hi && hi - lo <= 0x100000)
                Mark(lo, hi - lo, 0);
            static const bool logThreads = std::getenv("PM_RB_THREADS") != nullptr;
            if (logThreads)
                std::printf("[rb] thread %08X out of the set, stack %08X-%08X\n", t, lo, hi);
        }
    // Runs at every checkpoint: a page is in the set at its first set granule (a full count was ~33M steps).
    std::fill(g_pageInSet.begin(), g_pageInSet.end(), 0);
    constexpr uint32_t kGranules = kPage >> kGranuleShift;
    for (uint32_t i = 0; i < 0x40000u; ++i)
        if (uint32_t ofs, guest; PageInfo(i, ofs, guest))
        {
            const uint8_t* gr = &g_set[ofs >> kGranuleShift];
            g_pageInSet[i] = std::memchr(gr, 1, kGranules) != nullptr;
        }
    static bool once = false;
    if (!once)
    {
        once = true;
        const size_t granules = size_t(std::count(g_set.begin(), g_set.end(), uint8_t(1)));
        std::printf("[rb] set: %d of %zu heaps, %.1f MB\n", heaps, std::size(kHeaps), granules * 32 / 1048576.0);
    }
}

struct Frame
{
    uint32_t number = 0;
    std::vector<uint32_t> pages;   // dirty-map indices
    std::vector<uint8_t> before;   // their content at the frame's start, kPage each
    std::vector<uint8_t> pads;     // PADRead results during the frame, 48 bytes per call
    uint32_t updates = 0;          // gfTaskScheduler update passes (main loop catch-up count)
    uint32_t retrace = 0;          // guest VIGetRetraceCount at the frame's start
    uint64_t io = 0;               // sched::IoCount() at the frame's start
    PPCContext regs{};             // main thread registers at the frame's start (loop locals live in r14-r31)
    std::vector<uint8_t> lc;       // locked cache (0xE0000000, 16 KB) at the frame's start: code keeps data there
};

std::vector<uint8_t> g_shadow;     // RAM at the last frame start
std::vector<uint8_t> g_check;      // RAM before a sync-test rewind
std::deque<Frame> g_frames;        // undo records, oldest first
std::vector<uint8_t> g_padsNow;    // pads read in the current frame
uint32_t g_updatesNow = 0;         // update passes in the current frame
uint32_t g_retraceNow = 0;         // guest retrace count at the current frame's start
PPCContext g_regsNow{};            // main thread registers at the current frame's start
std::vector<uint8_t> g_lcNow;      // locked cache at the current frame's start
uint64_t g_ioNow = 0;              // sched::IoCount() at the current frame's start
uint32_t g_skipped = 0;            // sync tests skipped for I/O in the window
bool g_ignoreIo = std::getenv("PM_RB_IGNORE_IO") != nullptr; // sync test: rewind across async I/O too (as sessions do)
bool g_alt = std::getenv("PM_RB_ALT") != nullptr; // sync test: first replay with altered inputs (a misprediction)
bool g_altPass = false;
uint32_t g_replayFrom = 0;
uint32_t g_frame = 0;              // current frame number
bool g_started = false;

int g_testN = 0, g_testEvery = 30;
uint32_t g_testFrom = 1200;
bool g_replaying = false;
uint32_t g_replayEnd = 0;          // frame number at which the replay is compared
size_t g_padCall = 0;              // PADRead index within the frame (replay)
std::vector<uint32_t> g_windowPages;

void Config()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    if (const char* e = std::getenv("PM_RB_SYNCTEST"))
        g_testN = std::atoi(e);
    if (g_testN < 0 || g_testN > int(kMaxFrames) - 1)
        g_testN = 0;
    if (const char* e = std::getenv("PM_RB_EVERY"))
        g_testEvery = std::max(1, std::atoi(e));
    if (const char* e = std::getenv("PM_RB_FROM"))
        g_testFrom = uint32_t(std::strtoul(e, nullptr, 10));
}

uint8_t* Host(uint32_t guest) { return mem::Host(guest); }

void Snapshot(std::vector<uint8_t>& to)
{
    std::memcpy(to.data(), Host(0x80000000u), kMem1);
    std::memcpy(to.data() + kMem1, Host(mem::HOMES_BASE), kHomes);
    std::memcpy(to.data() + kMem1 + kHomes, Host(0x90000000u), kMem2);
}

void Start()
{
    g_shadow.resize(kShadowSize);
    Snapshot(g_shadow);
    BuildSet();
    std::memset(g_ppcDirtyPages, 0, sizeof(g_ppcDirtyPages));
    g_started = true;
    std::printf("[rb] started at frame %u (sync test %d frames every %d)\n", g_frame, g_testN, g_testEvery);
}

// Pages written since the last call -> record of the frame that just ended; shadow updated.
Frame Collect(uint32_t number)
{
    Frame f;
    f.number = number;
    for (uint32_t i = 0; i < 0x40000u; ++i)
    {
        if (!g_ppcDirtyPages[i])
            continue;
        g_ppcDirtyPages[i] = 0;
        uint32_t ofs, guest;
        if (!PageInfo(i, ofs, guest))
            continue;
        f.pages.push_back(i);
        f.before.insert(f.before.end(), g_shadow.begin() + ofs, g_shadow.begin() + ofs + kPage);
        std::memcpy(g_shadow.data() + ofs, Host(guest), kPage);
    }
    return f;
}

uint32_t Read32(uint32_t guest)
{
    uint32_t v;
    std::memcpy(&v, Host(guest), 4);
    return __builtin_bswap32(v);
}

// RAM back to the start of frame `to`: the records from the newest down to `to` put back. The records
// stay (a deterministic replay rebuilds the same ones; their pads drive it).
bool ExcludedWord(uint32_t guest)
{
    for (const Range& r : g_excludeWords)
        if (guest - r.addr < r.size)
            return true;
    return false;
}

void Rewind(uint32_t to)
{
    std::erase_if(g_alarms, [to](const SeenAlarm& a) { return a.frame != UINT32_MAX && a.frame >= to; });
    uint8_t keep[16][0x40];
    const std::vector<Range>& ex = g_excludeWords;
    for (size_t k = 0; k < ex.size(); ++k)
        std::memcpy(keep[k], Host(ex[k].addr), ex[k].size);
    for (auto it = g_frames.rbegin(); it != g_frames.rend() && it->number >= to; ++it)
        for (size_t k = 0; k < it->pages.size(); ++k)
        {
            uint32_t ofs, guest;
            if (!g_pageInSet[it->pages[k]])
                continue;
            PageInfo(it->pages[k], ofs, guest);
            const uint8_t* src = it->before.data() + k * kPage;
            for (uint32_t g = 0; g < kPage; g += 32)
                if (g_set[(ofs + g) >> kGranuleShift])
                {
                    std::memcpy(Host(guest + g), src + g, 32);
                    std::memcpy(g_shadow.data() + ofs + g, src + g, 32);
                }
        }
    for (size_t k = 0; k < ex.size(); ++k)
    {
        std::memcpy(Host(ex[k].addr), keep[k], ex[k].size);
        if (uint32_t ofs; ShadowOfs(ex[k].addr, ofs))
            std::memcpy(g_shadow.data() + ofs, keep[k], ex[k].size);
    }
    std::memset(g_ppcDirtyPages, 0, sizeof(g_ppcDirtyPages));
}

uint32_t Word(const uint8_t* p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

Frame* FindMut(uint32_t number)
{
    for (Frame& f : g_frames)
        if (f.number == number)
            return &f;
    return nullptr;
}

const Frame* Find(uint32_t number)
{
    for (const Frame& f : g_frames)
        if (f.number == number)
            return &f;
    return nullptr;
}

void Compare()
{
    // Pages written in the window, original run (g_windowPages) or replay (dirty now).
    std::vector<uint32_t> pages = g_windowPages;
    for (uint32_t i = 0; i < 0x40000u; ++i)
        if (g_ppcDirtyPages[i])
            pages.push_back(i);
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    int bad = 0;
    for (uint32_t i : pages)
    {
        uint32_t ofs, guest;
        if (!g_pageInSet[i] || !PageInfo(i, ofs, guest))
            continue;
        const uint8_t* now = Host(guest);
        const uint8_t* was = g_check.data() + ofs;
        if (std::memcmp(now, was, kPage) == 0)
            continue;
        uint32_t first = 0, count = 0;
        for (uint32_t b = 0; b < kPage; ++b)
            if (now[b] != was[b] && g_set[(ofs + b) >> kGranuleShift] && !ExcludedWord(guest + b))
            {
                if (!count)
                    first = b;
                ++count;
            }
        if (!count)
            continue;
        if (bad++ < 24)
            std::printf("[rb]   page %08X: %u bytes differ from +%03X (was %08X, replay %08X)\n", guest, count, first,
                Word(was + (first & ~3u)), Word(now + (first & ~3u)));
    }
    std::printf("[rb] sync test at frame %u (%u skipped for I/O so far): %zu pages in the window, %d differ\n", g_frame, g_skipped, pages.size(), bad);
    std::fflush(stdout);
}

uint64_t Fnv(const uint8_t* p, size_t n, uint64_t h = 1469598103934665603ull)
{
    for (size_t k = 0; k < n; ++k)
        h = (h ^ p[k]) * 1099511628211ull;
    return h;
}

// Page hash for checkpoints and the start sync: 8 bytes a step in four independent lanes (byte-wise FNV over the
// ~72 MB set made every checkpoint frame take 150-230 ms: the stutter every 2 s online). Both sides run this same
// code, so only equality matters.
uint64_t PageHash(const uint8_t* p)
{
    uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull, d = 0x27D4EB2F165667C5ull;
    for (uint32_t k = 0; k < kPage; k += 32)
    {
        uint64_t w[4];
        std::memcpy(w, p + k, 32);
        a = (a ^ w[0]) * 0xFF51AFD7ED558CCDull, a ^= a >> 29;
        b = (b ^ w[1]) * 0xFF51AFD7ED558CCDull, b ^= b >> 29;
        c = (c ^ w[2]) * 0xFF51AFD7ED558CCDull, c ^= c >> 29;
        d = (d ^ w[3]) * 0xFF51AFD7ED558CCDull, d ^= d >> 29;
    }
    uint64_t h = a ^ (b * 0x9E3779B97F4A7C15ull) ^ (c * 0xC2B2AE3D27D4EB4Full) ^ (d * 0x165667B19E3779F9ull);
    h ^= h >> 33, h *= 0xFF51AFD7ED558CCDull, h ^= h >> 33;
    return h;
}

// PM_RB_HASH=[<scene>[#<visit>]@]<reads> (default scene scMelee, visit 1): at that frame start, write one hash
// per set page (granule-masked, like Compare), one per heap outside the set, and the main registers to
// PM_RB_HASH_OUT (default rb_hash.txt). Diffing two instances' files shows what differs at a session start.
void HashDump(const PPCContext& ctx)
{
    static const char* spec = std::getenv("PM_RB_HASH");
    static bool done = false;
    if (!spec || done)
        return;
    std::string scene = "scMelee";
    uint32_t visit = 1;
    const char* reads = spec;
    if (const char* at = std::strchr(spec, '@'))
    {
        scene.assign(spec, at);
        if (size_t h = scene.find('#'); h != std::string::npos)
        {
            visit = uint32_t(std::strtoul(scene.c_str() + h + 1, nullptr, 10));
            scene.resize(h);
        }
        reads = at + 1;
    }

    if (PmReadsInScene(scene.c_str(), visit) < std::strtoll(reads, nullptr, 10))
        return;
    done = true;
    BuildSet();
    const char* out = std::getenv("PM_RB_HASH_OUT");
    FILE* f = std::fopen(out ? out : "rb_hash.txt", "w");
    if (!f)
        return;
    std::vector<uint8_t> page(kPage);
    for (uint32_t i = 0; i < 0x40000u; ++i)
    {
        uint32_t ofs, guest;
        if (!g_pageInSet[i] || !PageInfo(i, ofs, guest))
            continue;
        std::memcpy(page.data(), Host(guest), kPage);
        for (uint32_t b = 0; b < kPage; ++b)
            if (!g_set[(ofs + b) >> kGranuleShift] || ExcludedWord(guest + b))
                page[b] = 0;
        std::fprintf(f, "page %08X %016llX\n", guest, (unsigned long long)Fnv(page.data(), kPage));
    }
    for (const auto& [name, r] : g_heaps)
    {
        bool inSet = false;
        for (const char* n : kHeaps)
            inSet |= name == n;
        if (!inSet && r.second > r.first && r.second - r.first < 0x2000000u)
            std::fprintf(f, "heap %s %08X-%08X %016llX\n", name.c_str(), r.first, r.second,
                (unsigned long long)Fnv(Host(r.first), r.second - r.first));
    }
    for (int k = 14; k < 32; ++k)
        std::fprintf(f, "r%d %08X\n", k, (&ctx.r0)[k].u32);
    for (int k = 14; k < 32; ++k)
        std::fprintf(f, "f%d %016llX\n", k, (unsigned long long)(&ctx.f0)[k].u64);
    std::fclose(f);
    std::printf("[rb] hash dump written at %s#%u read %s\n", scene.c_str(), visit, reads);
}
} // namespace

// Frame-locked sound (while rollback runs; the scheduler's wall-clock AX frames are off): at the start of
// frame f+1 the AX frames of frame f run (audio::TicksForFrame), each followed by a yield so the woken nw4r sound
// thread (prio 4, above the main thread's 16) runs until it blocks again. Live and re-simulated frames do the
// same at the same point, so sound state is a function of the frame; re-simulated frames are muted.
// Session start, both sides, before the start sync: finish the disc reads in flight, so nw4r's TaskThread (the music
// stream reader) rests at its message queue. Its OSThread and stack are not in the set, its locks (8049ED58,
// 804DD080) and queue (804DD0A4) are: a host state taken mid-read left the joiner with locks held by an idle thread
// that nothing wakes, its music stream stuck, and every checkpoint different (about 1 session in 10, 2026-11-24).
// PM_NET_TEST_MIDREAD=host|join: that side runs AX frames until a read is in flight first (repro); PM_NET_NOSETTLE=1: skip the fix.
void SettleIo(PPCContext& ctx)
{
    auto yield = [&] {
        PPCContext c = ctx;
        GUEST(OSYieldThread)(c, mem::base);
    };
    const char *test = std::getenv("PM_NET_TEST_MIDREAD"), *side = std::getenv("PM_NET");
    if (test && side && !std::strcmp(test, side))
    {
        int n = 0;
        for (; n < 4000 && !sched::IoPending(); ++n)
        {
            sched::RunInterrupt([] { audio::RunFrame(); });
            yield();
        }
        std::printf("[net] test: read in flight %d after %d AX frames\n", int(sched::IoPending()), n);
    }
    const bool pending = sched::IoPending();
    const uint32_t owner = mem::Read32(0x8049ED60u);
    int n = 0;
    if (!std::getenv("PM_NET_NOSETTLE"))
        for (; n < 256 && sched::RunDeferred(); ++n)
            yield();
    std::printf("[net] start: read in flight %d, stream lock %08X; settled in %d steps, read in flight %d, stream lock %08X\n",
        int(pending), owner, n, int(sched::IoPending()), mem::Read32(0x8049ED60u));
}

void RunSoundFrame(PPCContext& ctx, uint32_t frame, bool resim, bool drainIo)
{
    static const bool noAx = std::getenv("PM_NO_AX") != nullptr;
    if (noAx)
        return;
    // PM_RB_SOUNDPAGES=1: learning the set. Counts the pages outside the set the sound frame dirties, and the
    // 32-byte granules outside the set it changes in DOL data/bss 80490000-805D0000 (sound and OS objects share pages).
    static const bool learn = std::getenv("PM_RB_SOUNDPAGES") != nullptr;
    static std::map<uint32_t, uint32_t> seen, granules;
    constexpr uint32_t kLo = 0x80490000u, kHi = 0x805D0000u;
    std::vector<uint8_t> saved, before;
    if (learn)
    {
        saved.assign(std::begin(g_ppcDirtyPages), std::end(g_ppcDirtyPages));
        std::memset(g_ppcDirtyPages, 0, sizeof(g_ppcDirtyPages));
        before.assign(Host(kLo), Host(kLo) + (kHi - kLo));
    }
    audio::mute = resim;
    // PM_RB_SNDLOG=1: per sound frame, hashes of the sound state before/after (original vs replay comparison).
    static const int sndLog = std::getenv("PM_RB_SNDLOG") ? std::atoi(std::getenv("PM_RB_SNDLOG")) : 0; // 1 = hashes, 2 = counts only
    auto hashRange = [](uint32_t a, uint32_t n) {
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < n; ++i)
            if (uint32_t o; ShadowOfs(a + i, o) && g_set[o >> kGranuleShift]) // set bytes only (comparable across peers)
                h = (h ^ Host(a)[i]) * 1099511628211ull;
        return h;
    };
    int pre = 0;
    const int ioAtStart = int(sched::IoPending());
    uint64_t hPre = 0;
    auto sndHash = [&] { return hashRange(0x90199800u, 0x90DE5000u - 0x90199800u) ^ (hashRange(0x90DE9000u, 0x90E61400u - 0x90DE9000u) * 3) ^ (hashRange(0x804E4840u, 0x4100u) * 5) ^ (hashRange(0x80497F00u, 0x5D00u) * 7) ^ (hashRange(0x804CA340u, 0x804DD120u - 0x804CA340u) * 11) ^ (hashRange(0x805A0A20u, 0x120u) * 13); };
    const uint64_t h0 = sndLog == 1 ? sndHash() : 0;
    int post = 0;
    // Replies to reads the frame's own code issued (e.g. a stream start): a live frame got them in its VI wait,
    // before these AX frames; a re-simulated frame has no VI wait, so they run here, in the same order.
    for (int k = 0; k < 64 && drainIo && sched::RunDeferred(); ++k, ++pre)
    {
        PPCContext c = ctx;
        GUEST(OSYieldThread)(c, mem::base);
    }
    hPre = sndLog == 1 ? sndHash() : 0;
    std::vector<uint64_t> tickHashes;
    struct OnExit { std::function<void()> f; ~OnExit() { f(); } } logAtEnd{ [&] {
        if (sndLog)
        {
            std::printf("[snd] frame %u %s pre %d io %d in %016llX afterpre %016llX out %016llX ticks", frame, resim ? "replay" : "orig", pre,
                ioAtStart, (unsigned long long)h0, (unsigned long long)hPre, (unsigned long long)(sndLog == 1 ? sndHash() : uint64_t(post)));
            for (uint64_t t : tickHashes)
                std::printf(" %08X", uint32_t(t));
            std::printf("\n");
        }
    } };
    for (uint32_t n = audio::TicksForFrame(frame); n; --n)
    {
        sched::RunInterrupt([] { audio::RunFrame(); });
        if (sndLog == 1)
            tickHashes.push_back(sndHash());
        PPCContext c = ctx;
        GUEST(OSYieldThread)(c, mem::base);
        if (sndLog == 1)
            tickHashes.push_back(sndHash());
    }
    // Replies to reads the sound frame issued (nw4r TaskThread stream loads; DVD data is copied at issue): run
    // them here so every sound-side thread is back at rest before the frame's snapshot. Live frames already
    // drained them in the VI wait; re-simulated frames have no VI wait.
    for (int k = 0; k < 64 && drainIo && sched::RunDeferred(); ++k, ++post)
    {
        PPCContext c = ctx;
        GUEST(OSYieldThread)(c, mem::base);
    }
    audio::mute = false;
    if (learn)
    {
        for (uint32_t a = 0; a < kHi - kLo; a += 32)
            if (std::memcmp(before.data() + a, Host(kLo + a), 32) && [&] { uint32_t o; return ShadowOfs(kLo + a, o) && !g_set[o >> kGranuleShift]; }())
                ++granules[kLo + a];
        for (uint32_t i = 0; i < 0x40000u; ++i)
        {
            if (g_ppcDirtyPages[i] && !g_pageInSet[i])
                ++seen[0x80000000u + (i << kPageShift)];
            g_ppcDirtyPages[i] |= saved[i];
        }
        if (frame % 600 == 599)
        {
            std::printf("[rb] sound frame pages outside the set (frame %u):", frame);
            for (auto& [g, n] : seen)
                std::printf(" %08X:%u", g, n);
            std::printf("\n[rb] sound frame granules (frame %u):", frame);
            for (auto& [g, n] : granules)
                std::printf(" %08X:%u", g, n);
            std::printf("\n");
            std::fflush(stdout);
        }
    }
}

// Main loop frame start (gfPadSystem::updateSystem from the loop).
void FrameStart(PPCContext& ctx)
{
    Config();
    const bool sessionMode = session::Enabled() || (g_started && !g_testN);
    if (!g_testN && !sessionMode)
        return;
    bool beginning = false;
    if (!g_started)
    {
        if (sessionMode)
        {
            // The session syncs state at its barrier and calls SessionStart (frame 0 starts now).
            if (!session::TryBegin(ctx))
                return;
            beginning = true;
        }
        else
        {
            if (g_frame >= g_testFrom - 1)
                Start();
            ++g_frame;
            return;
        }
    }
    // Close the frame that just ended. A replayed frame rebuilds its record (a session may have changed its
    // inputs, so the old undo data is stale) and keeps the record's pads.
    if (!beginning)
    {
        RunSoundFrame(ctx, g_frame - 1, g_replaying, true);
        Frame f = Collect(g_frame - 1);
        // PM_RB_VERIFY=<k>: every k frames, set pages whose live content differs from the shadow right after
        // Collect = writes that never marked the dirty map (a later rewind would restore stale bytes).
        static const int verify = std::getenv("PM_RB_VERIFY") ? std::atoi(std::getenv("PM_RB_VERIFY")) : 0;
        if (verify > 0 && g_frame % uint32_t(verify) == 0)
            for (uint32_t i = 0, shown = 0; i < 0x40000u && shown < 8; ++i)
            {
                uint32_t ofs, guest;
                if (!g_pageInSet[i] || !PageInfo(i, ofs, guest))
                    continue;
                for (uint32_t w = 0; w < kPage; w += 4)
                    if (g_set[(ofs + w) >> kGranuleShift] && std::memcmp(Host(guest + w), g_shadow.data() + ofs + w, 4))
                    {
                        std::printf("[rb] unmarked write: frame %u %08X shadow %08X live %08X\n", g_frame, guest + w,
                            Word(g_shadow.data() + ofs + w), Read32(guest + w));
                        std::memcpy(g_shadow.data() + ofs + w, Host(guest + w), 4);
                        ++shown;
                    }
            }
        f.updates = g_updatesNow;
        f.retrace = g_retraceNow;
        f.regs = g_regsNow;
        f.io = g_ioNow;
        f.lc = g_lcNow;
        if (Frame* old = FindMut(f.number))
        {
            if (g_testN && old->updates != f.updates)
                std::printf("[rb]   frame %u: %u update passes on replay, %u originally\n", f.number, f.updates, old->updates);
            f.pads = std::move(old->pads);
            *old = std::move(f);
        }
        else
        {
            f.pads = std::move(g_padsNow);
            g_frames.push_back(std::move(f));
            while (g_frames.size() > kMaxFrames)
                g_frames.pop_front();
        }
    }
    g_padsNow.clear();
    g_padCall = 0;
    g_updatesNow = 0;

    int64_t sessionTarget = -1;
    bool endedReplay = false;
    if (g_replaying && g_frame == g_replayEnd && g_altPass)
    {
        // PM_RB_ALT: the window ran once with altered inputs; rewind again and run it with the real ones.
        g_altPass = false;
        BuildSet();
        gxbridge::Submit();
        Rewind(g_replayFrom);
        if (const Frame* f = Find(g_replayFrom))
        {
            timebase::SetGuestRetraceCount(f->retrace);
            ctx = f->regs;
            ctx.fpscr.setcsr(ctx.fpscr.csr); // host FP mode follows the restored context
            if (f->lc.size() == mem::LOCKED_CACHE_SIZE)
                std::memcpy(Host(mem::LOCKED_CACHE), f->lc.data(), f->lc.size());
        }
        g_frame = g_replayFrom;
    }
    else if (g_replaying && g_frame == g_replayEnd)
    {
        endedReplay = true;
        if (g_testN)
            Compare();
        g_replaying = false;
        g_windowPages.clear();
    }
    if (sessionMode && !beginning && !g_replaying)
    {
        sessionTarget = session::BeforeFrame(g_frame);
        if (!g_started)
            return; // the session ended
    }
    if (sessionTarget >= 0)
    {
        const uint32_t to = uint32_t(sessionTarget);
        if (const Frame* f = Find(to); !f || f->io != sched::IoCount() || sched::IoPending())
            std::printf("[rb] session rollback %u -> %u spans I/O (pending %d, count %llu, window start %llu)\n", g_frame, to,
                int(sched::IoPending()), (unsigned long long)sched::IoCount(), (unsigned long long)(f ? f->io : ~0ull));
        BuildSet();
        gxbridge::Submit(); // pending GX commands reference display lists the rewind would change
        Rewind(to);
        if (const Frame* f = Find(to))
        {
            timebase::SetGuestRetraceCount(f->retrace);
            ctx = f->regs;
            ctx.fpscr.setcsr(ctx.fpscr.csr); // host FP mode follows the restored context
            if (f->lc.size() == mem::LOCKED_CACHE_SIZE)
                std::memcpy(Host(mem::LOCKED_CACHE), f->lc.data(), f->lc.size());
        }
        g_replayEnd = g_frame;
        g_frame = to;
        g_replaying = true;
    }
    else if (sessionMode || beginning || endedReplay)
    {
    }
    else if (!g_replaying && g_frame >= g_testFrom && g_frame % g_testEvery == 0 && g_frames.size() > size_t(g_testN) && !g_ignoreIo &&
             (sched::IoPending() || !Find(g_frame - uint32_t(g_testN)) ||
              Find(g_frame - uint32_t(g_testN))->io != sched::IoCount()))
    {
        // Async I/O in the window (a load's data and callback are outside the set): no rewind across it.
        if (++g_skipped <= 3)
            std::printf("[rb] skip at frame %u: I/O pending %d, count %llu, window start %llu\n", g_frame, int(sched::IoPending()),
                (unsigned long long)sched::IoCount(),
                (unsigned long long)(Find(g_frame - uint32_t(g_testN)) ? Find(g_frame - uint32_t(g_testN))->io : ~0ull));
    }
    else if (!g_replaying && g_frame >= g_testFrom && g_frame % g_testEvery == 0 && g_frames.size() > size_t(g_testN))
    {
        const uint32_t to = g_frame - uint32_t(g_testN);
        g_check.resize(kShadowSize);
        Snapshot(g_check);
        g_windowPages.clear();
        for (const Frame& f : g_frames)
            if (f.number >= to)
                g_windowPages.insert(g_windowPages.end(), f.pages.begin(), f.pages.end());
        BuildSet();
        gxbridge::Submit();
        Rewind(to);
        if (const Frame* f = Find(to))
        {
            timebase::SetGuestRetraceCount(f->retrace);
            ctx = f->regs;
            ctx.fpscr.setcsr(ctx.fpscr.csr); // host FP mode follows the restored context
            if (f->lc.size() == mem::LOCKED_CACHE_SIZE)
                std::memcpy(Host(mem::LOCKED_CACHE), f->lc.data(), f->lc.size());
        }
        g_replayEnd = g_frame;
        g_replayFrom = to;
        g_altPass = g_alt;
        g_frame = to;
        g_replaying = true;
    }
    if (std::getenv("PM_RB_READS"))
        std::printf("[rb] frame %u %s: main thread read the timebase %llu times\n", g_frame - 1, g_replaying ? "replay" : "orig",
            (unsigned long long)timebase::ThreadReads(Read32(0x800000E4u)));
    if (sessionMode)
        session::AtFrameStart(g_frame); // live or re-simulated: checkpoint hashes
    timebase::SetFrame(g_frame);
    g_retraceNow = timebase::GuestRetraceCount();
    g_regsNow = ctx;
    g_ioNow = sched::IoCount();
    g_lcNow.assign(Host(mem::LOCKED_CACHE), Host(mem::LOCKED_CACHE) + mem::LOCKED_CACHE_SIZE);
    if (static bool once = false; !once && (once = true))
        std::printf("[rb] frame start sp %08X\n", ctx.r1.u32);
    ++g_frame;
}

void OnAlarm(uint32_t alarm)
{
    if (std::none_of(g_alarms.begin(), g_alarms.end(), [alarm](const SeenAlarm& a) { return a.addr == alarm; }))
        g_alarms.push_back({ alarm, g_started ? g_frame - 1 : UINT32_MAX });
}

void OnHeap(const std::string& name, uint32_t head, uint32_t end)
{
    g_heaps[name] = { head, end };
    std::erase_if(g_alarms, [&](const SeenAlarm& a) { return a.addr >= head && a.addr < end; });
    if (std::getenv("PM_RB_HEAPS"))
        std::printf("[rb] heap %s %08X-%08X\n", name.c_str(), head, end);
}

uint32_t Read32Pub(uint32_t guest) { return Read32(guest); }

bool Resimulating() { return g_replaying; }
bool PageInSet(uint32_t index) { return g_pageInSet[index] != 0; }
uint32_t LiveFrame() { return g_frame - 1; }

void SessionStart()
{
    g_frames.clear();
    g_replaying = false;
    g_frame = 0;
    Start();
}

void SessionStop()
{
    g_started = false;
    g_replaying = false;
    g_frames.clear();
    timebase::EndFrameMode();
}

// One hash per set page (granule-masked like Compare), for the session's start sync.
// startSync: the wider session start set (BuildSet); it stays built for ApplyPage until the next BuildSet.
void PageHashes(std::vector<std::pair<uint32_t, uint64_t>>& out, bool startSync)
{
    BuildSet(startSync);
    // Desync checksums leave the Tmp heap out (still rewound): per-frame scratch whose struct copies carry
    // stale stack bytes (8105DBCC vanilla, 8105C38C REX) that can differ two checkpoints in a row, then heal.
    // The sound handle id counter 805A01D4 is rewound and start-synced but not hashed: playSE outcomes depend
    // on voice slots the sound thread frees on wall-clock time, so it can drift by a start and never heal.
    const uint32_t soundLo = startSync ? 0 : 0x805A01D4, soundSize = startSync ? 0 : 4;
    uint32_t tmpLo = 0, tmpSize = 0;
    if (auto t = g_heaps.find("Tmp"); !startSync && t != g_heaps.end())
        tmpLo = t->second.first, tmpSize = t->second.second - t->second.first;
    // The Sound heap is rewound but not hashed either: it is not start-synced and holds per-PC sound settings
    // from each player's save (two installs differed in one volume float, 90346C7C 0 vs 1.0, from the first
    // checkpoint on, with gameplay identical). Gameplay never reads it back.
    uint32_t sndLo = 0, sndSize = 0;
    if (auto t = g_heaps.find("Sound"); !startSync && t != g_heaps.end())
        sndLo = t->second.first, sndSize = t->second.second - t->second.first;
    std::vector<Range> cut(g_excludeWords.begin(), g_excludeWords.end()); // byte-exact holes in the hash
    for (Range r : { Range{ tmpLo, tmpSize }, Range{ soundLo, soundSize }, Range{ sndLo, sndSize } })
        if (r.size)
            cut.push_back(r);
    std::vector<uint8_t> page(kPage);
    for (uint32_t i = 0; i < 0x40000u; ++i)
    {
        uint32_t ofs, guest;
        if (!g_pageInSet[i] || !PageInfo(i, ofs, guest))
            continue;
        std::memcpy(page.data(), Host(guest), kPage);
        for (uint32_t g = 0; g < kPage; g += 1u << kGranuleShift)
            if (!g_set[(ofs + g) >> kGranuleShift])
                std::memset(page.data() + g, 0, 1u << kGranuleShift);
        for (const Range& r : cut)
        {
            const uint64_t lo = std::max<uint64_t>(r.addr, guest), hi = std::min<uint64_t>(uint64_t(r.addr) + r.size, uint64_t(guest) + kPage);
            if (lo < hi)
                std::memset(page.data() + (lo - guest), 0, size_t(hi - lo));
        }
        out.push_back({ guest, PageHash(page.data()) });
    }
}

const uint8_t* PageData(uint32_t guest) { return Host(guest); }

// One set page with the bytes outside the set zeroed (what PageHashes hashes).
void MaskedPage(uint32_t guest, uint8_t* out)
{
    uint32_t ofs;
    std::memcpy(out, Host(guest), kPage);
    if (!ShadowOfs(guest, ofs))
        return;
    for (uint32_t b = 0; b < kPage; ++b)
        if (!g_set[(ofs + b) >> kGranuleShift] || ExcludedWord(guest + b))
            out[b] = 0;
}

// The host's page content into this instance: set granules only (the rest belongs to state outside the set).
void ApplyPage(uint32_t guest, const uint8_t* page)
{
    uint32_t ofs;
    if (!ShadowOfs(guest, ofs))
        return;
    mem::MarkDirty(guest, kPage);
    for (uint32_t b = 0; b < kPage; ++b)
        if (g_set[(ofs + b) >> kGranuleShift] && !ExcludedWord(guest + b))
            Host(guest)[b] = page[b];
}

// A closed frame's recorded input for one port (every PADRead of that frame).
bool PatchPad(uint32_t frame, int port, const uint8_t* pad)
{
    Frame* f = FindMut(frame);
    if (!f)
        return false;
    for (size_t at = 0; at + 48 <= f->pads.size(); at += 48)
        std::memcpy(f->pads.data() + at + 12 * port, pad, 12);
    return true;
}

// Hash of the whole set (desync check).
uint64_t SetHash()
{
    std::vector<std::pair<uint32_t, uint64_t>> h;
    PageHashes(h, false);
    uint64_t all = 1469598103934665603ull;
    for (auto& [g, v] : h)
        all = Fnv(reinterpret_cast<const uint8_t*>(&v), 8, all);
    return all;
}
void HashDumpPub(const PPCContext& ctx) { HashDump(ctx); }
bool Active() { return g_started; }

void OnUpdate()
{
    ++g_updatesNow;
}

// PADRead(status[4]): while replaying, the recorded pads go to status and true is returned (the caller
// skips its own read); otherwise false, and RecordPads keeps what the caller filled in.
bool ReplayPads(uint8_t* base, uint32_t status)
{
    if (!g_started || !g_replaying)
        return false;
    if (const Frame* f = Find(g_frame - 1); f && (g_padCall + 1) * 48 <= f->pads.size())
    {
        mem::MarkDirty(status, 48);
        std::memcpy(base + status, f->pads.data() + g_padCall * 48, 48);
        if (g_altPass)
        {
            base[status] |= 0x01;      // A
            base[status + 2] = 100;    // stick right
            base[status + 12] |= 0x02; // port 2: B
        }
    }
    ++g_padCall;
    return true;
}

void RecordPads(const uint8_t* base, uint32_t status)
{
    if (g_started)
        g_padsNow.insert(g_padsNow.end(), base + status, base + status + 48);
}
} // namespace rollback

// Menu frame lock (PM_MENU_LOCK=1, later the shared-CSS lockstep): one pad sample per main-loop frame and one update
// pass per frame, like a running rollback session, but sound stays on the wall clock (no rollback here).
namespace menulock
{
bool g_on = std::getenv("PM_MENU_LOCK") && std::atoi(std::getenv("PM_MENU_LOCK")) != 0;
bool On() { return g_on && !rollback::Active(); }
void Set(bool on)
{
    if (g_on && !on && !rollback::Active())
        timebase::EndFrameMode(); // back to wall time (continues from the last frame time)
    g_on = on;
}
}

HLE_DECLARE_ORIG(updateSystem__11gfPadSystemFv);
HLE(updateSystem__11gfPadSystemFv)
{
    const bool loop = uint32_t(ctx.lr) == 0x800171D0u;
    const uint32_t pads = ctx.r3.u32;
    if (loop)
    {
        // +48 counts retraces since the last frame (VI callback, wall clock): one per frame while rollback runs,
        // also for updateSystem itself and for checkpoints taken at the frame start.
        if (rollback::Active())
            mem::Write32(pads + 48, 1);
        rollback::FrameStart(ctx);
        // Menu lockstep: AX frames frame-locked too (like a running session), so screens that wait on a sound
        // leave at the same frame on both PCs (wall-clock AX made scBoot / stage select go apart). I/O replies stay
        // with the scheduler here (draining them at the frame start made the boot screen itself differ).
        // The time base too: screens that wait on OSTime (the boot save prompts) last a fixed number of frames
        // instead of wall time (the host stayed ~60 frames longer on scBoot while the other side caught up).
        if (menulock::On())
        {
            static uint32_t lockFrame = 0;
            timebase::SetFrame(lockFrame);
            rollback::RunSoundFrame(ctx, lockFrame++, false, true);
        }
        if (rollback::Active() || menulock::On())
        {
            // Pads are sampled by gfPadSystem's periodic alarm (wall clock, 0..n samples per frame); while
            // rollback runs the alarm does nothing and each frame takes exactly one sample here.
            PPCContext c = ctx;
            c.r3.u64 = pads;
            GUEST(updateLow__11gfPadSystemFv)(c, base);
            mem::Write32(pads + 48, 1);
        }
        rollback::HashDumpPub(ctx);
    }
    HLE_ORIG(updateSystem__11gfPadSystemFv)(ctx, base);
    // The loop runs clamp(gfPadSystem +48, 1, 3) update passes: retraces counted since the last frame (VI
    // side, wall clock). While rollback runs every frame is exactly one pass, on every peer and on replay.
    if (loop && (rollback::Active() || menulock::On()))
        mem::Write32(pads + 48, 1);
}

HLE_DECLARE_ORIG(fn_80017618);
HLE(fn_80017618) // gfTaskScheduler update pass (main loop inner loop)
{
    rollback::OnUpdate();
    HLE_ORIG(fn_80017618)(ctx, base);
}

// gfHeapManager::createHeap(heapId, name, arena, size): remember the heap's range by name.
HLE_DECLARE_ORIG(createHeap__13gfHeapManagerFiPCcii);
HLE(createHeap__13gfHeapManagerFiPCcii)
{
    const uint32_t id = ctx.r3.u32, size = ctx.r6.u32;
    const std::string name(reinterpret_cast<const char*>(base + ctx.r4.u32));
    HLE_ORIG(createHeap__13gfHeapManagerFiPCcii)(ctx, base);
    PPCContext c = ctx;
    c.r3.u64 = id;
    GUEST(getHeap__13gfHeapManagerFQ25Heaps8HeapType)(c, base);
    if (const uint32_t head = c.r3.u32)
    {
        if (std::getenv("PM_RB_HEAPS"))
        {
            std::printf("[rb] heap %s id %u size %08X head %08X:", name.c_str(), id, size, head);
            for (uint32_t k = 0; k < 0x40; k += 4)
                std::printf(" %08X", rollback::Read32Pub(head + k));
            std::printf("\n");
        }
        rollback::OnHeap(name, head, rollback::Read32Pub(head + 0x8)); // heap object: +4 start, +8 end
    }
}

// Main loop render pass. Re-simulated frames run its CPU side (it writes state in the set: camera and
// projection data, gfApplication fields) but skip fn_80023AE4 (display copy + VI wait) and drop the GX
// commands they produced, so a rollback of n frames runs in one host frame.
namespace gxfifo { extern std::vector<uint8_t> gpu; }
HLE_DECLARE_ORIG(fn_8001789C);
HLE(fn_8001789C)
{
    // The pass copies first and draws its scene after (presented by the next pass's copy), so the FIFO holds
    // the last real frame's scene here: only what this re-simulated pass adds is dropped.
    const size_t keep = gxfifo::gpu.size();
    HLE_ORIG(fn_8001789C)(ctx, base);
    if (rollback::Resimulating() && gxfifo::gpu.size() > keep)
        gxfifo::gpu.resize(keep);
}

HLE_DECLARE_ORIG(fn_80023AE4);
namespace timebase { extern uint32_t g_frozenThread; }
HLE(fn_80023AE4)
{
    if (rollback::Resimulating())
        return;
    timebase::g_frozenThread = mem::Read32(0x800000E4u);
    // PM_RB_VIWRITES=1: set pages dirtied during the display copy + VI wait (interrupt work, other threads).
    static const bool viWrites = std::getenv("PM_RB_VIWRITES") != nullptr;
    std::vector<uint8_t> saved;
    if (viWrites && rollback::Active())
    {
        saved.assign(std::begin(g_ppcDirtyPages), std::end(g_ppcDirtyPages));
        std::memset(g_ppcDirtyPages, 0, sizeof(g_ppcDirtyPages));
    }
    HLE_ORIG(fn_80023AE4)(ctx, base);
    if (!saved.empty())
    {
        static std::map<uint32_t, uint32_t> seen;
        static uint32_t calls = 0;
        for (uint32_t i = 0; i < 0x40000u; ++i)
        {
            if (g_ppcDirtyPages[i] && rollback::PageInSet(i))
                ++seen[0x80000000u + (i << 12)];
            g_ppcDirtyPages[i] |= saved[i];
        }
        if (++calls % 300 == 0)
        {
            std::printf("[rb] set pages written in VI waits (%u):", calls);
            for (auto& [g, n] : seen)
                std::printf(" %08X:%u", g, n);
            std::printf("\n");
        }
    }
    timebase::g_frozenThread = 0;
}

// gfPadSystem's periodic pad alarm: off while rollback runs (the frame start samples instead).
HLE_DECLARE_ORIG(_alarmCallback__11gfPadSystemFP7OSAlarmP9OSContext);
HLE(_alarmCallback__11gfPadSystemFP7OSAlarmP9OSContext)
{
    if (rollback::Active() || menulock::On())
        return;
    HLE_ORIG(_alarmCallback__11gfPadSystemFP7OSAlarmP9OSContext)(ctx, base);
}

// Every OSAlarm the game creates or sets stays out of the rewind set wherever it lives: alarms are linked into
// the OS alarm queue (interrupt-owned), and their fire times follow wall-clock decrementer work.
namespace rollback { void OnAlarm(uint32_t alarm); }
HLE_DECLARE_ORIG(OSCreateAlarm);
HLE(OSCreateAlarm)
{
    rollback::OnAlarm(ctx.r3.u32);
    HLE_ORIG(OSCreateAlarm)(ctx, base);
}
HLE_DECLARE_ORIG(OSSetAlarm);
HLE(OSSetAlarm)
{
    rollback::OnAlarm(ctx.r3.u32);
    HLE_ORIG(OSSetAlarm)(ctx, base);
}
HLE_DECLARE_ORIG(OSSetPeriodicAlarm);
HLE(OSSetPeriodicAlarm)
{
    rollback::OnAlarm(ctx.r3.u32);
    HLE_ORIG(OSSetPeriodicAlarm)(ctx, base);
}

// nw4r RemoteSpeakerManager's periodic alarm (6.7 ms, wall clock): it advances the AX remote speaker state
// (AX .sbss 805A0A9C, in the set). Off while rollback runs, like the pad alarm (Wii Remote speakers are silent).
HLE_DECLARE_ORIG(fn_801C2D8C);
HLE(fn_801C2D8C)
{
    if (rollback::Active())
        return;
    HLE_ORIG(fn_801C2D8C)(ctx, base);
}
