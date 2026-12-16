// In-game Online menu (docs/design_online.md): choosing the main menu's "Nintendo Wi-Fi Connection" tile
// opens this overlay instead of the game's Wi-Fi flow (Nintendo WFC is gone). It hosts / lists / joins Steam
// lobbies through pm_net (net/lobby_client.h). On GO the session is armed in this running game
// (session::Arm): both players then pick in Group > Brawl as P1 and the match runs online (MatchSetup at
// scMelee takes the picks). Drawn with Aurora's Dear ImGui between begin/end frame (gx_bridge Present).
// While it is open the guest's pads read neutral.
#include "lobby_client.h"
#include "room_ui.h"
#include <imgui.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace session { void Arm(int mode, int players); bool Running(); bool SharedCss(); }
#include "session_stats.h"

namespace online
{
namespace
{
net::LobbyClient g_client;
bool g_open = false;
bool g_armed = false;
std::string g_armedText;
std::string g_waitText; // set while the session waits for the other player (session MatchSetup)
// Pad -> ImGui keys (FeedPad from hle/pad.cpp, applied in Draw): the guest pad is GameCube-labelled whatever the
// controller, so A/B mean the printed buttons (ImGui's own gamepad map is positional: a GameCube B is "west",
// which ImGui reads as "hold for window list" and opened an "(Untitled)" switcher in the launcher).
std::vector<ImGuiKey> g_keys;
bool g_back = false, g_padPrimed = false;
uint16_t g_prevButtons = 0;
int g_stickX = 0, g_stickY = 0;

std::filesystem::path ExePath()
{
#ifdef _WIN32
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(p);
#else
    std::error_code ec;
    const auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::absolute("projectm") : p;
#endif
}
std::filesystem::path ExeDir() { return ExePath().parent_path(); }

// runtime/<build>/projectm(.exe) -> <root>; pm_net lives in the vanilla build dir (runtime/build on Windows,
// runtime/build_linux on Linux), built with the vanilla runtime.
std::filesystem::path Root() { return ExeDir().parent_path().parent_path(); }
std::filesystem::path PmNet()
{
#ifdef _WIN32
    return Root() / "runtime" / "build" / net::kPmNetName;
#else
    return Root() / "runtime" / "build_linux" / net::kPmNetName;
#endif
}

// Where to pick: vanilla's top tile is Group (> Brawl), P+/REX open their CSS from Versus.
#if defined(PM_PPLUS) || defined(PM_REX)
#define PM_VS_PATH "Versus"
#else
#define PM_VS_PATH "Group > Brawl"
#endif

const char* GameId()
{
#if defined(PM_REX)
    return "rex";
#elif defined(PM_PPLUS)
    return "pplus";
#else
    return "brawl";
#endif
}
} // namespace

bool Open() { return g_open; }
void SetWaiting(const char* text) { g_waitText = text ? text : ""; }
// A message shown for 8 seconds (boot sync lost, the other player left).
namespace { std::string g_notice; double g_noticeUntil = 0; }
void Notice(const char* text)
{
    g_notice = text ? text : "";
    g_noticeUntil = -1; // set from ImGui time on the next Draw
}

void OpenMenu()
{
    g_open = true;
    g_padPrimed = false; // the A that opened the screen is not a press inside it
    if (g_client.tag.empty())
        g_client.tag = net::LobbyClient::MakeTag(GameId(), ExePath());
    std::printf("[online] menu opened\n");
    std::fflush(stdout);
}

// Port 1 while the screen is open (GameCube PADStatus: buttons, stick X/Y), from hle/pad.cpp before it neutralizes
// the pads. D-pad/stick -> arrow keys, A -> Space (activate), B -> back.
void FeedPad(uint16_t buttons, int8_t sx, int8_t sy)
{
    if (!g_open)
        return;
    if (!g_padPrimed)
    {
        g_padPrimed = true;
        g_prevButtons = buttons;
        g_stickX = sx > 50 ? 1 : sx < -50 ? -1 : 0;
        g_stickY = sy > 50 ? 1 : sy < -50 ? -1 : 0;
        return;
    }
    const uint16_t down = buttons & ~g_prevButtons;
    g_prevButtons = buttons;
    if (down & 0x0008) g_keys.push_back(ImGuiKey_UpArrow);
    if (down & 0x0004) g_keys.push_back(ImGuiKey_DownArrow);
    if (down & 0x0001) g_keys.push_back(ImGuiKey_LeftArrow);
    if (down & 0x0002) g_keys.push_back(ImGuiKey_RightArrow);
    if (down & 0x0100) g_keys.push_back(ImGuiKey_Space);
    if (down & 0x0200) g_back = true;
    auto axis = [](int v, int& last, ImGuiKey neg, ImGuiKey pos) {
        const int dir = v > 50 ? 1 : v < -50 ? -1 : std::abs(v) < 25 ? 0 : last;
        if (dir != last && dir != 0)
            g_keys.push_back(dir < 0 ? neg : pos);
        last = dir;
    };
    axis(sx, g_stickX, ImGuiKey_LeftArrow, ImGuiKey_RightArrow);
    axis(sy, g_stickY, ImGuiKey_DownArrow, ImGuiKey_UpArrow); // GameCube stick Y: up is positive
}

// Each presented frame, between aurora_begin_frame and aurora_end_frame.
// How-to line for an armed player. Shared CSS (session::SharedCss, default on): both pick on one character select.
std::string PickText(bool host)
{
    if (session::SharedCss())
        return std::string(PM_VS_PATH ": one character select for both of you. ") +
               (host ? "You are P1, the other player is P2. Press START when both picked, then pick the stage."
                     : "You are P2 (press A if your hand does not move), then pick.");
    return std::string(PM_VS_PATH ", pick your fighter as P1 and add a CPU as P2 (it becomes your opponent)") + (host ? ", then pick the stage." : ".");
}

void Draw()
{
    // Started from a launcher lobby (PM_NET=host|join): the session is armed already, no second lobby here.
    static bool fromEnv = [] {
        const char* m = std::getenv("PM_NET");
        if (!m || !*m)
            return false;
        g_armed = true;
        g_armedText = !std::strcmp(m, "spectate")
            ? "Spectating (lobby from the launcher): the game goes to the match by itself (leave the pad alone); the match comes from the host."
            : std::string("Online match (lobby from the launcher): ") + PickText(!std::strcmp(m, "host"));
        return true;
    }();
    (void)fromEnv;
    g_client.Poll();
    if (!g_client.goRole.empty())
    {
        // pm_net relays port 28100 (players) or 28110 (spectators): the session defaults.
        session::Arm(g_client.goRole == "host" ? 1 : g_client.goRole == "join" ? 2 : 3, g_client.goPlayers);
        g_armed = true;
        if (g_client.goRole == "spectate")
            g_armedText = "Spectating: the game goes to the match by itself (leave the pad alone); the match comes from the host.";
        else
            g_armedText = std::string("Online match with ") + (g_client.peerName.empty() ? "the host" : g_client.peerName) +
                          ": " + PickText(g_client.goRole == "host");
        std::printf("[online] session armed as %s\n", g_client.goRole.c_str());
        std::fflush(stdout);
        g_client.goRole.clear();
        g_open = false;
    }
    ImGuiIO& io = ImGui::GetIO();
    // Nav only while the menu is open: keyboard nav makes ImGui capture the keyboard (Aurora then keeps it from
    // the game's keyboard pad).
    // The pad drives it through FeedPad (keyboard keys), never ImGui's positional gamepad map.
    constexpr ImGuiConfigFlags kNav = ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags = g_open ? io.ConfigFlags | kNav : io.ConfigFlags & ~kNav;
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    // Down and up queued together: ImGui trickles them over two frames, i.e. one key press.
    for (ImGuiKey k : g_keys)
        io.AddKeyEvent(k, true), io.AddKeyEvent(k, false);
    g_keys.clear();
    const bool back = g_back;
    g_back = false;
    // The how-to badge stays until the match session runs (not over the match); wait messages always show.
    if (!g_notice.empty())
    {
        if (g_noticeUntil < 0)
            g_noticeUntil = ImGui::GetTime() + 8;
        if (ImGui::GetTime() > g_noticeUntil)
            g_notice.clear();
    }
    if (!g_notice.empty() && g_waitText.empty())
    {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 16), ImGuiCond_Always, ImVec2(0.5f, 0));
        ImGui::SetNextWindowBgAlpha(0.8f);
        ImGui::Begin("##online_notice", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::SetWindowFontScale(1.4f * io.DisplaySize.y / 720.f);
        ImGui::TextUnformatted(g_notice.c_str());
        ImGui::End();
    }
    if (((g_armed && !session::Running()) || !g_waitText.empty()) && !g_open)
    {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 16), ImGuiCond_Always, ImVec2(0.5f, 1));
        ImGui::SetNextWindowBgAlpha(0.7f);
        ImGui::Begin("##online_badge", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::SetWindowFontScale(1.4f * io.DisplaySize.y / 720.f);
        ImGui::TextUnformatted(g_waitText.empty() ? g_armedText.c_str() : g_waitText.c_str());
        ImGui::End();
    }
    // Connection readout during an online match: one line in the corner, F2 for the details.
    if (const session::Stats st = session::GetStats(); st.running)
    {
        static bool details = false;
        if (ImGui::IsKeyPressed(ImGuiKey_F2, false))
            details = !details;
        const float sc = io.DisplaySize.y / 720.f;
        const ImVec4 good(0.45f, 0.9f, 0.55f, 1), warn(1, 0.8f, 0.35f, 1), bad(1, 0.45f, 0.4f, 1);
        const ImVec4 pingCol = st.pingMs < 0 ? warn : st.pingMs < 60 ? good : st.pingMs < 120 ? warn : bad;
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 10 * sc, 10 * sc), ImGuiCond_Always, ImVec2(1, 0));
        ImGui::SetNextWindowBgAlpha(details ? 0.8f : 0.45f);
        ImGui::Begin("##netstats", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::SetWindowFontScale(1.1f * sc);
        if (st.spectating)
            ImGui::TextUnformatted("Spectating");
        else
        {
            if (st.pingMs < 0)
                ImGui::TextColored(pingCol, "Ping --");
            else
                ImGui::TextColored(pingCol, "Ping %.0f ms", st.pingMs);
            ImGui::SameLine();
            ImGui::TextColored(st.desync ? bad : good, st.desync ? "  OUT OF SYNC" : "  in sync");
            if (details)
            {
                ImGui::Text("Input delay   %d frames", st.delay);
                ImGui::Text("Rollbacks     %.1f /s (total %u, %u frames)", st.rollbacksPerSec, st.rollbacks, st.rolledFrames);
                ImGui::Text("Max rollback  %u frames", st.maxRollback);
                ImGui::Text("Frame skew    %+.2f (time sync)", st.skew);
                ImGui::Text("Waits         %u", st.stalls);
                ImGui::TextDisabled("F2 to hide");
            }
            else
                ImGui::TextDisabled("F2 details");
        }
        ImGui::End();
    }
    if (!g_open)
        return;
    const float s = io.DisplaySize.y / 720.f;
    ImGui::SetNextWindowSize(ImVec2(760 * s, 480 * s), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowFocus();
    bool keep = true;
    if (ImGui::Begin("Online", &keep, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings))
    {
        ImGui::SetWindowFontScale(1.7f * s);
        if (g_armed)
        {
            ImGui::TextWrapped("%s", g_armedText.c_str());
            if (ImGui::Button("OK"))
                g_open = false;
        }
        else
        {
            using S = net::LobbyClient;
            S& c = g_client;
            ImGui::TextWrapped("Rollback netplay, 2 to 4 players. Both players need the same build. B or Esc closes.");
            ImGui::Separator();
            if (c.state == S::Off)
            {
                // Two ways (docs/design_online.md "Direct play"): Steam rooms, or a join code / address without Steam.
                ImGui::TextWrapped("Steam rooms: public or private rooms, invites, spectators. Steam must be running.");
                if (ImGui::Button("Connect to Steam"))
                    c.Start(PmNet(), Root() / "logs" / "pm_net.log");
                ImGui::Spacing();
                ImGui::TextWrapped("Direct play: no Steam. The host gets a join code, the others type it in.");
                if (ImGui::Button("Direct play"))
                    c.Start(PmNet(), Root() / "logs" / "pm_net.log", true);
            }
            else if (c.state == S::Starting)
                ImGui::TextUnformatted(c.direct ? "Starting..." : "Starting Steam...");
            else
            {
                if (c.direct)
                    ImGui::TextUnformatted("Direct play (no Steam)");
                else
                    ImGui::Text("Signed in as %s", c.me.c_str());
                if (c.state == S::Ready && !c.directJoining)
                {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Back"))
                        c.Stop();
                }
                net::DrawRooms(c, s);
            }
            if (!c.message.empty())
            {
                ImGui::PushStyleColor(ImGuiCol_Text, c.messageError ? ImVec4(1, 0.55f, 0.48f, 1) : ImVec4(0.75f, 0.8f, 0.9f, 1));
                ImGui::TextWrapped("%s", c.message.c_str());
                ImGui::PopStyleColor();
            }
        }
    }
    ImGui::End();
    if (!keep || back || ImGui::IsKeyPressed(ImGuiKey_Escape))
        g_open = false; // the lobby stays (reopen from the Online tile)
}
} // namespace online
