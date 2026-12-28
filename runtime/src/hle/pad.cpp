// GameCube controller (PAD) without SI: XInput pad 0 -> port 1. PAD functions are unnamed in the
// decomp; identified by their callers in gfPadSystem:
//   fn_80215E68 PADInit (gfPadSystem ctor), fn_80215FC4 PADRead (updateLowGC),
//   fn_80215C54 PADReset, fn_802162A4 PADControlMotor (motor functions).
// Input: Aurora's SDL3 PAD layer once the window exists (gamepads, remapping profiles, keyboard
// defaults below), XInput pad 0 before that or without a GPU (PM_NO_GPU).
// PM_AUTOPRESS=1 taps A once a second (headless testing through prompts).
// PM_INPUT_SCRIPT="<from>[-<to>]:<tok>+<tok>,..." drives port 1 by PADRead count (one per frame).
//   Tokens: A B X Y Z L R START UP DOWN LEFT RIGHT SX<n> SY<n> (stick -100..100). Without -<to> an
//   entry holds 3 reads. PM_AUTOPRESS stops at the first script entry.
//   "<scene>@<from>[-<to>]:..." counts reads since that scene started (OSReport "x -> <scene>"),
//   e.g. scSelctCharacter@60:A; load timing then does not shift the script.
//   "<scene>#<n>@..." applies only on the n-th visit of that scene (1-based).
//   "P<n>/..." drives port n (1-4) instead of port 1, e.g. P2/scSelctCharacter@100:A.
//   Token DUMP: at the entry's first read, write MEM1 to <PM_RAMDUMP>.<n> (n = 1, 2, ... in dump order),
//   e.g. to find a menu cursor by diffing dumps taken on different tiles.
#include <SDL3/SDL_gamepad.h>
#include <string>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <vector>
#include "ppc_recomp_shared.h"
#include "hooks.h"
#include "../memory.h"

#ifdef _WIN32 // XInput fallback (PM_PAD_XINPUT / no GPU); other hosts use Aurora's SDL3 pads only
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xinput.h>
#pragma comment(lib, "xinput.lib")
#endif

// Aurora host PADStatus (TARGET_PC layout); filled by pad_aurora.cpp.
struct HostPADStatus { uint16_t button; int8_t stickX, stickY, substickX, substickY; uint8_t triggerL, triggerR, analogA, analogB; int8_t err; uint32_t extButton; };
static_assert(sizeof(HostPADStatus) == 16);
bool PmPadReadAurora(void* status4);
void PmDumpMem1(); // main.cpp
namespace gxbridge { uint64_t Frames(); }

namespace
{
    // PADStatus (12 bytes): button u16, stickX/Y s8, substickX/Y s8, triggerL/R u8, analogA/B u8, err s8
    constexpr uint16_t PAD_LEFT = 0x0001, PAD_RIGHT = 0x0002, PAD_DOWN = 0x0004, PAD_UP = 0x0008;
    constexpr uint16_t PAD_Z = 0x0010, PAD_R = 0x0020, PAD_L = 0x0040, PAD_A = 0x0100, PAD_B = 0x0200;
    constexpr uint16_t PAD_X = 0x0400, PAD_Y = 0x0800, PAD_START = 0x1000, PAD_USE_ORIGIN = 0x0080;
    constexpr int8_t PAD_ERR_NONE = 0, PAD_ERR_NO_CONTROLLER = -1;

    bool autoPress = std::getenv("PM_AUTOPRESS") != nullptr;
    uint32_t readCount = 0;

    struct ScriptEntry { std::string scene; uint32_t visit; uint32_t from, to; uint16_t buttons; int8_t sx, sy; bool stick; bool dump; int port; };
    std::string curScene;
    uint32_t sceneStart = 0;
    uint32_t sceneVisit = 0;
    std::map<std::string, uint32_t> visits;
    std::vector<ScriptEntry> LoadScript()
    {
        std::vector<ScriptEntry> v;
        const char* env = std::getenv("PM_INPUT_SCRIPT");
        if (!env)
            return v;
        std::string all(env);
        size_t pos = 0;
        while (pos < all.size())
        {
            size_t end = all.find(',', pos);
            std::string e = all.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            pos = end == std::string::npos ? all.size() : end + 1;
            size_t colon = e.find(':');
            if (colon == std::string::npos)
                continue;
            ScriptEntry s{};
            if (e.size() > 3 && e[0] == 'P' && e[1] >= '1' && e[1] <= '4' && e[2] == '/')
            {
                s.port = e[1] - '1';
                e = e.substr(3);
                colon = e.find(':');
            }
            size_t at = e.find('@');
            if (at != std::string::npos && at < colon)
            {
                s.scene = e.substr(0, at);
                size_t hash = s.scene.find('#');
                if (hash != std::string::npos)
                {
                    s.visit = uint32_t(std::strtoul(s.scene.c_str() + hash + 1, nullptr, 10));
                    s.scene.resize(hash);
                }
                e = e.substr(at + 1);
                colon = e.find(':');
            }
            s.from = uint32_t(std::strtoul(e.c_str(), nullptr, 10));
            size_t dash = e.find('-');
            s.to = dash != std::string::npos && dash < colon ? uint32_t(std::strtoul(e.c_str() + dash + 1, nullptr, 10)) : s.from + 2;
            std::string toks = e.substr(colon + 1);
            size_t tp = 0;
            while (tp <= toks.size())
            {
                size_t te = toks.find('+', tp);
                std::string t = toks.substr(tp, te == std::string::npos ? std::string::npos : te - tp);
                tp = te == std::string::npos ? toks.size() + 1 : te + 1;
                static const struct { const char* n; uint16_t b; } names[] = {
                    { "A", PAD_A }, { "B", PAD_B }, { "X", PAD_X }, { "Y", PAD_Y }, { "Z", PAD_Z }, { "L", PAD_L }, { "R", PAD_R },
                    { "START", PAD_START }, { "UP", PAD_UP }, { "DOWN", PAD_DOWN }, { "LEFT", PAD_LEFT }, { "RIGHT", PAD_RIGHT } };
                if (t == "DUMP")
                    s.dump = true;
                if (t.size() > 2 && t[0] == 'S' && (t[1] == 'X' || t[1] == 'Y'))
                {
                    (t[1] == 'X' ? s.sx : s.sy) = int8_t(std::atoi(t.c_str() + 2));
                    s.stick = true;
                    continue;
                }
                for (auto& n : names)
                    if (t == n.n)
                        s.buttons |= n.b;
            }
            v.push_back(s);
        }
        return v;
    }
    std::vector<ScriptEntry> script = LoadScript();
    bool ScriptsPort(int port)
    {
        for (const auto& e : script)
            if (e.port == port)
                return true;
        return false;
    }

    HostPADStatus host[4];
    bool ReadAurora() { return PmPadReadAurora(host); }

    int8_t Axis(int16_t v) { return int8_t(int32_t(v) * 100 / 32767); }

    bool useAurora = false;

    void Fill(uint32_t s, int port)
    {
        mem::MarkDirty(s, 12);
        memset(mem::Host(s), 0, 12);
        uint16_t buttons = 0;
        int8_t sx = 0, sy = 0, cx = 0, cy = 0;
        uint8_t tl = 0, tr = 0;
        bool connected = false;

        if (useAurora)
        {
            const HostPADStatus& h = host[port];
            if (h.err == 0)
            {
                connected = true;
                buttons = h.button & 0x1F7F; // drop host-only bits; USE_ORIGIN set below
                sx = h.stickX; sy = h.stickY; cx = h.substickX; cy = h.substickY;
                tl = h.triggerL; tr = h.triggerR;
#ifdef PM_PPLUS
                // Project+/REX read the digital L/R bit for air dodge / wavedash, the pause quit
                // (L+R+A+Start), camera and stage alts. Analog-only sources (GameCube adapter through
                // SDL, which reports no trigger click) never set it: click at a deep press like the real
                // trigger (Aurora's own digital press reads as 180, same threshold).
                if (tl >= 180) buttons |= PAD_L;
                if (tr >= 180) buttons |= PAD_R;
#endif
            }
        }
#ifdef _WIN32
        else if (XINPUT_STATE xs{}; XInputGetState(port, &xs) == ERROR_SUCCESS)
        {
            connected = true;
            const auto& g = xs.Gamepad;
            if (g.wButtons & XINPUT_GAMEPAD_A) buttons |= PAD_A;
            if (g.wButtons & XINPUT_GAMEPAD_B) buttons |= PAD_B;
            if (g.wButtons & XINPUT_GAMEPAD_X) buttons |= PAD_X;
            if (g.wButtons & XINPUT_GAMEPAD_Y) buttons |= PAD_Y;
            if (g.wButtons & XINPUT_GAMEPAD_START) buttons |= PAD_START;
            if (g.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) buttons |= PAD_Z;
            if (g.wButtons & XINPUT_GAMEPAD_DPAD_UP) buttons |= PAD_UP;
            if (g.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) buttons |= PAD_DOWN;
            if (g.wButtons & XINPUT_GAMEPAD_DPAD_LEFT) buttons |= PAD_LEFT;
            if (g.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) buttons |= PAD_RIGHT;
            sx = Axis(g.sThumbLX); sy = Axis(g.sThumbLY);
            cx = Axis(g.sThumbRX); cy = Axis(g.sThumbRY);
            tl = g.bLeftTrigger; tr = g.bRightTrigger;
            if (tl > 200) buttons |= PAD_L;
            if (tr > 200) buttons |= PAD_R;
        }
#endif
        // Autopress until the script starts: its first read, or for a scene entry, until that scene is reached
        // (reads per scene vary with load time vs frame rate, so scene-relative scripts are the stable kind).
        static bool scriptReached = false;
        if (!script.empty() && !script.front().scene.empty() && script.front().scene == curScene)
            scriptReached = true;
        const bool beforeScript = script.empty() || (script.front().scene.empty() ? readCount < script.front().from : !scriptReached);
        if (port == 0 && autoPress && beforeScript)
        {
            connected = true;
            if (readCount % 60 < 3)
                buttons |= PAD_A;
        }
        if (ScriptsPort(port))
        {
            connected = true;
            for (const auto& e : script)
            {
                if (e.port != port)
                    continue;
                if (!e.scene.empty() && (e.scene != curScene || (e.visit && e.visit != sceneVisit)))
                    continue;
                uint32_t t = e.scene.empty() ? readCount : readCount - sceneStart;
                if (e.dump && t == e.from)
                    PmDumpMem1();
                if (t >= e.from && t <= e.to)
                {
                    buttons |= e.buttons;
                    if (e.stick) { sx = e.sx; sy = e.sy; }
                }
            }
        }

        uint8_t* p = mem::Host(s);
        if (!connected)
        {
            p[10] = uint8_t(PAD_ERR_NO_CONTROLLER);
            return;
        }
        mem::Write16(s, buttons | PAD_USE_ORIGIN);
        p[2] = uint8_t(sx); p[3] = uint8_t(sy); p[4] = uint8_t(cx); p[5] = uint8_t(cy);
        p[6] = tl; p[7] = tr;
        p[10] = uint8_t(PAD_ERR_NONE);
    }
}

// Reads since the current visit of `scene` began, or -1 when another scene runs (net/rollback.cpp).
uint32_t PmSceneVisit() { return sceneVisit; }

int64_t PmReadsInScene(const char* scene, uint32_t visit)
{
    if (curScene != scene || (visit && visit != sceneVisit))
        return -1;
    return int64_t(readCount) - int64_t(sceneStart);
}

namespace session { void MatchSetup(); void StagePicked(); void OnScene(const std::string& scene); }
void PmPadScene(const std::string& scene)
{
    curScene = scene;
    sceneStart = readCount;
    sceneVisit = ++visits[scene];
    // PM_RAND_SEED=<n> (tests): g_mtRand state (805A00B8 +4) set as each character select starts, so two runs
    // with the same frame-locked inputs (PM_MENU_LOCK) see the same random CSS.
    if (scene == "scSelctCharacter")
        if (const char* r = std::getenv("PM_RAND_SEED"))
            mem::Write32(0x805A00BCu, uint32_t(std::strtoul(r, nullptr, 0)));
    session::OnScene(scene);
    if (!script.empty())
        std::printf("[pad] scene %s #%u at read %u\n", scene.c_str(), sceneVisit, readCount);
    // Debug: on entering stage select, log the CSS picks (gmGlobalModeMelee player init data:
    // g_GameGlobal 805A00E0 -> +8 modeMelee -> +0x98 + i*0x5C, byte 0 = CSS slot id, +5 color file)
    // and apply PM_FORCE_SLOT=<player>=<slot id>[,...] (e.g. pick a CPU's fighter deterministically).
    // PM_FORCE_STAGE=<srStageKind> (e.g. 2 = Final Destination): the match's stage, set as scMelee starts
    // (gmGlobalModeMelee +0x1A), so scripted test matches are reproducible.
    // PM_PICK_STAGE=<srStageKind> (tests): the stage as if picked on stage select (set as that screen closes, before the
    // match's heaps are laid out). PM_FORCE_STAGE does the same, and also swaps it as the match scene starts.
    static std::string lastScene;
    if (scene == "scMemoryChange" && lastScene == "scSelStage")
        if (const char* f = std::getenv("PM_PICK_STAGE") ? std::getenv("PM_PICK_STAGE") : std::getenv("PM_FORCE_STAGE"))
            if (const uint32_t gg = mem::Read32(0x805A00E0), melee = gg ? mem::Read32(gg + 8) : 0; melee)
            {
                std::printf("[pad] stage picked %u -> %s\n", mem::Read16(melee + 0x1A), f);
                mem::Write16(melee + 0x1A, uint16_t(std::strtoul(f, nullptr, 0)));
                if (const uint32_t sel = mem::Read32(gg + 0x14))
                    mem::Write32(sel + 0x20, uint32_t(std::strtoul(f, nullptr, 0)));
            }
    if (scene == "scMemoryChange" && lastScene == "scSelStage")
        session::StagePicked(); // netplay: the host's stage, before this scene reads the pick
    lastScene = scene;
    if (scene == "scMelee")
        if (const char* f = std::getenv("PM_FORCE_STAGE"))
            if (const uint32_t gg = mem::Read32(0x805A00E0), melee = gg ? mem::Read32(gg + 8) : 0; melee)
            {
                std::printf("[pad] stage kind %u -> %s\n", mem::Read16(melee + 0x1A), f);
                mem::Write16(melee + 0x1A, uint16_t(std::strtoul(f, nullptr, 0)));
            }
    if (scene == "scMelee")
        session::MatchSetup(); // netplay: both sides take the same picks and rules (net/session.cpp)
    if (scene == "scSelStage" && !script.empty())
    {
        const uint32_t gg = mem::Read32(0x805A00E0), melee = gg ? mem::Read32(gg + 8) : 0;
        if (melee)
        {
            if (const char* f = std::getenv("PM_FORCE_SLOT"))
                for (const char* p = f; *p;)
                {
                    char* e;
                    unsigned i = std::strtoul(p, &e, 10), id = *e == '=' ? std::strtoul(e + 1, &e, 0) : 0x100;
                    // <player>=<slot>[:<costume>] (REX: some costumes are other fighters, e.g. 70:6 = Phantom Ganon)
                    const uint8_t costume = *e == ':' ? uint8_t(std::strtoul(e + 1, &e, 0)) : 0;
                    if (i < 4 && id < 0x100)
                    {
                        mem::Host(melee + 0x98 + i * 0x5C)[0] = uint8_t(id), mem::Host(melee + 0x98 + i * 0x5C)[5] = costume, mem::Host(melee + 0x98 + i * 0x5C)[6] = costume;
                        if (const uint32_t sel = mem::Read32(gg + 0x10)) // gmSelCharData copy (+0xB8)
                            mem::Host(sel + 0xB8 + i * 0x5C)[0] = uint8_t(id), mem::Host(sel + 0xB8 + i * 0x5C)[5] = costume, mem::Host(sel + 0xB8 + i * 0x5C)[6] = costume;
                    }
                    p = *e ? e + 1 : e;
                }
            // PM_FORCE_HUMAN=<player>[,...]: that player becomes a human on its own port (type byte +1 = 0),
            // e.g. a 2-human netplay test match from the one-player CSS script.
            if (const char* f = std::getenv("PM_FORCE_HUMAN"))
                for (const char* p = f; *p;)
                {
                    char* e;
                    unsigned i = std::strtoul(p, &e, 10);
                    if (i < 4 && mem::Host(melee + 0x98 + i * 0x5C)[1] != 3)
                    {
                        mem::Host(melee + 0x98 + i * 0x5C)[1] = 0;
                        if (const uint32_t sel = mem::Read32(gg + 0x10))
                            mem::Host(sel + 0xB8 + i * 0x5C)[1] = 0;
                    }
                    p = *e ? e + 1 : e;
                }
            // PM_FORCE_CPU=<player>[,...]: that player joins as a CPU (type byte +1 = 1), also from "none",
            // e.g. a 4-fighter test match from the one-player CSS script.
            if (const char* f = std::getenv("PM_FORCE_CPU"))
                for (const char* p = f; *p;)
                {
                    char* e;
                    unsigned i = std::strtoul(p, &e, 10);
                    if (i < 4)
                    {
                        mem::Host(melee + 0x98 + i * 0x5C)[1] = 1;
                        if (const uint32_t sel = mem::Read32(gg + 0x10))
                            mem::Host(sel + 0xB8 + i * 0x5C)[1] = 1;
                    }
                    p = *e ? e + 1 : e;
                }
            for (unsigned i = 0; i < 4; i++)
            {
                const uint8_t* d = mem::Host(melee + 0x98 + i * 0x5C);
                std::printf("[pad] css pick %u: slot %u state %u color file %d bytes", i, d[0], d[1], int8_t(d[5]));
                for (unsigned k = 0; k < 0x20; k++)
                    std::printf(" %02X", d[k]);
                std::printf("\n");
            }
        }
    }
}

namespace rollback { bool ReplayPads(uint8_t* base, uint32_t status); void RecordPads(const uint8_t* base, uint32_t status); uint32_t LiveFrame(); }
namespace session { void OnPads(uint8_t* base, uint32_t status, uint32_t frame); void MenuPads(uint8_t* base, uint32_t status); }

HOOK(80215E68) { ctx.r3.u64 = 1; }   // PADInit
HOOK(80215C54) { ctx.r3.u64 = 1; }   // PADReset(mask)
HOOK(802162A4) {}                     // PADControlMotor(chan, cmd)

// PADRead(PADStatus status[4])
// In-game Online menu (net/online_overlay.cpp; P+ "Play Online" tile too, see below). Vanilla main menu: the top-level cursor is at 815313A0
// (mirrored at 815250C0): 0 Group, 1 Solo, 2 Nintendo Wi-Fi Connection (found by RAM diffs, 2026-11-12). A on the
// Wi-Fi tile opens our overlay instead of the game's WFC flow; while the overlay is open every port reads
// neutral (its widgets take the pad through SDL/ImGui).
namespace online { bool Open(); void OpenMenu(); void FeedPad(uint16_t buttons, int8_t sx, int8_t sy); }
namespace session { bool Enabled(); bool Spectating(); }

// After GO (overlay) or a launcher-armed start (PM_NET), drive port 1 to the character select: A through the
// title screens, then on the top menu move the cursor to tile 0 (vanilla Group, P+/REX Versus) and A twice
// (Brawl / FIGHT is preselected in that submenu). It only acts after 60 reads without any real input, so the
// player can still steer; it stops for good at the first scSelctCharacter. Off under PM_INPUT_SCRIPT (the net
// tests drive the menus themselves) unless PM_AUTONAV=1; PM_AUTONAV=0 turns it off.
// A spectator goes on through the CSS and the stage select (any pick: MatchSetup takes the host's whole match
// head at scMelee) with the pick sequences of the net test scripts (tools/regress/net_*join.script), counted in
// reads since the scene started and repeated until the scene changes.
struct NavStep { uint16_t from, to, buttons; int8_t sx, sy; };
#if defined(PM_PPLUS) || defined(PM_REX)
static const NavStep kCssNav[] = { { 0, 400, 0, -100, -100 }, { 420, 429, 0, 100, 0 }, { 440, 476, 0, 0, 100 }, { 500, 502, PAD_A, 0, 0 },
    { 550, 700, 0, -100, -100 }, { 710, 733, 0, 100, 0 }, { 740, 742, 0, 0, 100 }, { 770, 772, PAD_A, 0, 0 },
    { 850, 852, PAD_START, 0, 0 }, { 950, 952, PAD_START, 0, 0 }, { 1050, 1052, PAD_START, 0, 0 } };
constexpr uint32_t kCssStart = 300, kCssPeriod = 1300;
#else
static const NavStep kCssNav[] = { { 0, 2, PAD_A, 0, 0 }, { 50, 90, 0, 0, 100 }, { 120, 122, PAD_A, 0, 0 }, { 150, 194, 0, 40, -100 },
    { 230, 232, PAD_A, 0, 0 }, { 310, 312, PAD_START, 0, 0 }, { 370, 372, PAD_START, 0, 0 }, { 430, 432, PAD_START, 0, 0 } };
constexpr uint32_t kCssStart = 150, kCssPeriod = 600;
#endif
static const NavStep kStageNav[] = { { 0, 2, PAD_A, 0, 0 }, { 100, 102, PAD_A, 0, 0 }, { 200, 202, PAD_START, 0, 0 } };
constexpr uint32_t kStageStart = 300, kStagePeriod = 300;

static bool SpectatorPicks(uint32_t s)
{
    const bool css = curScene == "scSelctCharacter";
    if (!css && curScene != "scSelStage")
        return false;
    const uint32_t start = css ? kCssStart : kStageStart, period = css ? kCssPeriod : kStagePeriod;
    const uint32_t t = readCount - sceneStart;
    uint16_t b = 0;
    int8_t sx = 0, sy = 0;
    const NavStep* steps = css ? kCssNav : kStageNav;
    const size_t count = css ? std::size(kCssNav) : std::size(kStageNav);
    for (size_t i = 0; t >= start && i < count; i++)
        if ((t - start) % period >= steps[i].from && (t - start) % period <= steps[i].to)
            b |= steps[i].buttons, sx = steps[i].sx ? steps[i].sx : sx, sy = steps[i].sy ? steps[i].sy : sy;
    mem::Write16(s, b | PAD_USE_ORIGIN);
    uint8_t* p = mem::Host(s);
    p[2] = uint8_t(sx), p[3] = uint8_t(sy), p[4] = p[5] = 0, p[6] = p[7] = 0;
    p[10] = uint8_t(PAD_ERR_NONE);
    return true;
}

static void OnlineAutoNav(uint32_t s, bool busy)
{
    static const bool log = std::getenv("PM_AUTONAV_LOG") != nullptr;
    if (log && curScene == "muMenuMain")
    {
        static uint32_t prev = ~0u;
        const uint32_t c = mem::Read32(0x815313A0), c2 = mem::Read32(0x81531020);
        if (((c << 16) ^ c2) != prev)
            std::printf("[online] menu cursor %u / %u at read %u (buttons %04X)\n", c, c2, readCount, mem::Read16(s));
        prev = (c << 16) ^ c2;
    }
    static const int mode = [] {
        const char* e = std::getenv("PM_AUTONAV");
        return e ? std::atoi(e) : (std::getenv("PM_INPUT_SCRIPT") ? 0 : 1);
    }();
    static bool wasArmed = false, active = false;
    static uint32_t idle = 0, tick = 0, lastCursor = ~0u, tries = 0;
    const bool armed = session::Enabled();
    if (armed && !wasArmed && mode && session::Spectating())
    {
        active = true;
        idle = tick = tries = 0;
        std::printf("[online] auto-nav to the character select\n");
        std::fflush(stdout);
    }
    wasArmed = armed;
    if (!active)
        return;
    const bool spectator = session::Spectating();
    // Players walk to the character select themselves (they may want to change the rules on the way;
    // the old idle-driven presses felt like someone else had the menu). Only spectators are driven.
    if (!armed || !spectator || curScene == "scMelee")
    {
        active = false;
        std::printf("[online] auto-nav %s in %s\n", armed ? "done" : "cancelled", curScene.c_str());
        std::fflush(stdout);
        return;
    }
    idle = busy ? 0 : idle + 1;
    if (idle < 60)
        return;
    if (spectator && SpectatorPicks(s))
        return;
#if defined(PM_PPLUS) || defined(PM_REX)
    const uint32_t cursor = mem::Read32(0x81531020);
#else
    const uint32_t cursor = mem::Read32(0x815313A0);
#endif
    // One press every 60 reads (held 3): menus drop presses during their fades, so repeat until the scene moves.
    if (tick++ % 60 >= 3)
        return;
    // The same word holds the submenu cursor. Vanilla Group submenu (cursor logs 2026-11-12): opens on 6 = Brawl
    // (A on 6 reaches sqVsMelee); UP/DOWN toggle 6 <-> 9 (A on 9 -> sqQuMelee). P+/REX Versus submenu opens on
    // FIGHT, so A only there.
#if defined(PM_PPLUS) || defined(PM_REX)
    const bool onTarget = cursor == 0 || cursor >= 6;
#else
    const bool onTarget = cursor == 0 || cursor == 6;
#endif
    uint16_t b = PAD_A;
    if (curScene == "muMenuMain" && !onTarget && cursor < 16)
    {
        // Top menu off tile 0: UP (Wi-Fi / Play Online sits under tile 0), LEFT when UP does not move it.
        if (tick % 60 == 1)
            tries = cursor == lastCursor ? tries + 1 : 0;
        lastCursor = cursor;
        b = (tries / 2) % 2 ? PAD_LEFT : PAD_UP;
    }
    if (log && tick % 60 == 1)
        std::printf("[online] auto-nav %s cursor %u press %04X (read %u)\n", curScene.c_str(), cursor, b, readCount);
    mem::Write16(s, b | PAD_USE_ORIGIN);
    mem::Host(s)[10] = uint8_t(PAD_ERR_NONE);
}

namespace controls { bool Open(); }
#if defined(PM_REX)
void RexOnlineTile(const std::string& scene); // rex_online_tile.cpp
#endif
namespace settings_menu { bool Open(); }

static void OnlineMenuPads(uint32_t s)
{
    static bool prevA = false;
    const bool a = (mem::Read16(s) & PAD_A) != 0;
#if defined(PM_REX) // checked first: REX builds also define PM_PPLUS
    // REX: no online tile; the Versus submenu's CODES tile opens Online instead of the code menu (user ask
    // 2026-11-14; the code menu crashed in gfPadReadThread anyway). Versus submenu cursor 81531020: 6 FIGHT,
    // 9 ROTATION, 8 CODES, 11 NAMES, and 8153105C reads 7 there (RAM dumps + PM_MENU_LOG 2026-11-14).
    const bool onWifi = mem::Read32(0x81531020) == 8 && mem::Read32(0x8153105C) == 7;
#elif defined(PM_PPLUS)
    // P+ top menu: 0 Versus, 1 Solo, 2 Play Online, 3 Vault, 4 Options, 5 Data; cursor 81531020, the word at
    // 8153105C holds cursor + 1 (RAM diffs, 2026-11-12).
    const bool onWifi = mem::Read32(0x81531020) == 2 && mem::Read32(0x8153105C) == 3;
#else
    const bool onWifi = mem::Read32(0x815313A0) == 2 && mem::Read32(0x815250C0) == 2;
#endif
    static const bool menuLog = std::getenv("PM_MENU_LOG") != nullptr; // top-menu words on each A press
    if (menuLog && a && !prevA)
        std::printf("[pad] A in %s: 81531020=%u 8153105C=%u 815313A0=%u\n", curScene.c_str(), mem::Read32(0x81531020),
                    mem::Read32(0x8153105C), mem::Read32(0x815313A0));
    if (a && !prevA && !online::Open() && curScene == "muMenuMain" && onWifi)
        online::OpenMenu();
    // Test: PM_ONLINE_OPEN=1 opens the Online screen once when the main menu first shows (no menu navigation).
    static bool autoOpen = std::getenv("PM_ONLINE_OPEN") != nullptr;
    if (autoOpen && curScene == "muMenuMain")
        autoOpen = false, online::OpenMenu();
    prevA = a;
    // Port 1 drives the Online screen (GameCube labels: A selects, B goes back), before the pads go neutral.
    online::FeedPad(mem::Read16(s), int8_t(mem::Host(s)[2]), int8_t(mem::Host(s)[3]));
    // Neutral while the overlay is open and after it closes until every button is up (the B/Esc that closed
    // it, or the A on "Start match", must not reach the menu as a fresh press).
    static bool hold = false;
    bool any = false;
    for (int port = 0; port < 4; port++)
        any |= (mem::Read16(s + port * 12) & 0x1F7F) != 0; // buttons (not the 0x80 origin bit)
    hold = online::Open() || controls::Open() || settings_menu::Open() || (hold && any);
    if (hold)
        for (int port = 0; port < 4; port++)
            std::memset(mem::Host(s + port * 12), 0, 10); // buttons, sticks, triggers (err byte kept)
    OnlineAutoNav(s, hold || any);
}

HOOK(80215FC4)
{
    uint32_t s = ctx.r3.u32;
    ctx.r3.u64 = 0;
    if (rollback::ReplayPads(base, s))
        return; // rollback re-simulation: recorded pads, script/read count untouched
    readCount++;
    static const bool perfLog = std::getenv("PM_PERF") != nullptr; // read rate vs retraces/frames
    if (perfLog && readCount % 600 == 0)
        std::printf("[pad] read %u (scene %s)\n", readCount, curScene.c_str());
    if (readCount % 60 == 1) // log the connected controllers whenever the set changes (bug reports)
    {
        int n = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&n);
        std::string names;
        for (int i = 0; i < n; i++)
            names += std::string(i ? ", " : "") + (SDL_GetGamepadNameForID(ids[i]) ? SDL_GetGamepadNameForID(ids[i]) : "?");
        SDL_free(ids);
        static std::string last = "-";
        if (names != last)
            std::printf("[pad] controllers (%d): %s\n", n, n ? names.c_str() : "none (keyboard only)"), last = names;
    }
    if (std::getenv("PM_PAD_LOG") && readCount % 100 == 0)
        std::printf("[pad] read %u at gx frame %llu\n", readCount, (unsigned long long)gxbridge::Frames());
    static const bool forceXInput = std::getenv("PM_PAD_XINPUT") != nullptr;
    useAurora = !forceXInput && ReadAurora();
    for (int port = 0; port < 4; port++)
        Fill(s + port * 12, port);
    OnlineMenuPads(s);
#if defined(PM_REX)
    RexOnlineTile(curScene); // Versus CODES tile drawn as ONLINE (rex_online_tile.cpp)
#endif
    session::MenuPads(base, s); // shared character select: lockstep pads (net/session.cpp)
    session::OnPads(base, s, rollback::LiveFrame());
    rollback::RecordPads(base, s);
}
