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

namespace session { void Arm(int mode); bool Running(); bool SharedCss(); }
#include "session_stats.h"

namespace online
{
namespace
{
#ifdef _WIN32
net::LobbyClient g_client;
#endif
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

std::filesystem::path ExeDir()
{
#ifdef _WIN32
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(p).parent_path();
#else
    return ".";
#endif
}

// runtime/<build>/projectm.exe -> <root>; pm_net.exe lives in runtime/build (built with the vanilla runtime).
std::filesystem::path Root() { return ExeDir().parent_path().parent_path(); }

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

void OpenMenu()
{
    g_open = true;
    g_padPrimed = false; // the A that opened the screen is not a press inside it
#ifdef _WIN32
    if (g_client.tag.empty())
    {
        wchar_t p[MAX_PATH];
        GetModuleFileNameW(nullptr, p, MAX_PATH);
        g_client.tag = net::LobbyClient::MakeTag(GameId(), p);
    }
    if (g_client.state == net::LobbyClient::Off && !g_armed)
        g_client.Start(Root() / "runtime" / "build" / "pm_net.exe", Root() / "logs" / "pm_net.log");
#endif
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
#ifdef _WIN32
    g_client.Poll();
    if (!g_client.goRole.empty())
    {
        // pm_net relays port 28100 (players) or 28110 (spectators): the session defaults.
        session::Arm(g_client.goRole == "host" ? 1 : g_client.goRole == "join" ? 2 : 3);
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
#endif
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
    // Full-screen Online screen in the game's menu style: dark backdrop over the menu, header tab top left,
    // content panel, hint strip at the bottom (like the mode descriptions under the menu tiles).
    const float W = io.DisplaySize.x, H = io.DisplaySize.y, s = H / 720.f;
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    bg->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W, H), IM_COL32(18, 22, 48, 245), IM_COL32(30, 18, 52, 245),
                                IM_COL32(8, 10, 24, 250), IM_COL32(10, 8, 26, 250));
    for (int i = 0; i < 6; i++) // slow diagonal light bands
    {
        const float x = std::fmod(float(ImGui::GetTime()) * 40 * s + i * 260 * s, W + 400 * s) - 200 * s;
        bg->AddQuadFilled(ImVec2(x, 0), ImVec2(x + 90 * s, 0), ImVec2(x - 110 * s, H), ImVec2(x - 200 * s, H),
                          IM_COL32(120, 140, 255, 10));
    }
    // Header tab: black slanted bar with the title, like the menus' SELECT MODE / VERSUS tab.
    const ImVec2 t0(40 * s, 28 * s), t1(430 * s, 74 * s);
    bg->AddQuadFilled(t0, ImVec2(t1.x, t0.y), ImVec2(t1.x - 22 * s, t1.y), ImVec2(t0.x, t1.y), IM_COL32(0, 0, 0, 230));
    bg->AddCircleFilled(ImVec2(t0.x + 30 * s, (t0.y + t1.y) * 0.5f), 14 * s, IM_COL32(230, 60, 60, 255));
    ImFont* font = ImGui::GetFont();
    bg->AddText(font, 30 * s, ImVec2(t0.x + 60 * s, t0.y + 7 * s), IM_COL32(235, 235, 240, 255), "ONLINE");
    bg->AddText(font, 18 * s, ImVec2(t0.x + 190 * s, t0.y + 14 * s), IM_COL32(150, 160, 190, 255), "Steam rooms, 1 vs 1");
    // Hint strip.
    const float stripY = H - 56 * s;
    bg->AddRectFilled(ImVec2(0, stripY), ImVec2(W, stripY + 34 * s), IM_COL32(0, 0, 0, 200));
    const char* hint = "D-pad / stick: move    A: select    B: back to the menu (your room stays open)";
    const ImVec2 hs = font->CalcTextSizeA(20 * s, FLT_MAX, 0, hint);
    bg->AddText(font, 20 * s, ImVec2((W - hs.x) * 0.5f, stripY + 7 * s), IM_COL32(225, 228, 238, 255), hint);

    // Content panel.
    ImGui::SetNextWindowPos(ImVec2(W * 0.5f, (t1.y + stripY) * 0.5f + 4 * s), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(W - 80 * s, 980 * s), stripY - t1.y - 36 * s), ImGuiCond_Always);
    ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(26 * s, 20 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 8 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * s, 8 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12 * s, 10 * s));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.04f, 0.05f, 0.11f, 0.88f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.55f, 0.6f, 0.9f, 0.35f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.16f, 0.18f, 0.9f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.92f, 0.25f, 0.25f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1, 0.35f, 0.3f, 1));
    ImGui::PushStyleColor(ImGuiCol_NavHighlight, ImVec4(1, 0.85f, 0.3f, 1));
    if (ImGui::Begin("##online_screen", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoMove))
    {
        ImGui::SetWindowFontScale(1.6f * s);
        if (g_armed)
        {
            ImGui::TextWrapped("%s", g_armedText.c_str());
            if (ImGui::Button("OK"))
                g_open = false;
        }
        else
        {
#ifdef _WIN32
            using S = net::LobbyClient;
            S& c = g_client;
            if (c.state == S::Off)
            {
                ImGui::TextWrapped("Play 1 vs 1 with rollback netcode. Host a public room, a private room with a code, or join "
                                   "one. Both players need the same game and Project Nexus version.");
                if (ImGui::Button("Connect to Steam"))
                    c.Start(Root() / "runtime" / "build" / "pm_net.exe", Root() / "logs" / "pm_net.log");
            }
            else if (c.state == S::Starting)
                ImGui::TextUnformatted("Connecting to Steam...");
            else
            {
                ImGui::TextDisabled("Signed in as %s", c.me.c_str());
                net::DrawRooms(c, s);
            }
            if (!c.message.empty())
            {
                ImGui::PushStyleColor(ImGuiCol_Text, c.messageError ? ImVec4(1, 0.55f, 0.48f, 1) : ImVec4(0.75f, 0.8f, 0.9f, 1));
                ImGui::TextWrapped("%s", c.message.c_str());
                ImGui::PopStyleColor();
            }
#else
            ImGui::TextUnformatted("Online play is Windows-only for now.");
#endif
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(5);
    if (back || ImGui::IsKeyPressed(ImGuiKey_Escape))
        g_open = false; // the room stays (reopen from the Online tile)
}
} // namespace online
