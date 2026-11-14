// In-game Online menu (docs/design_online.md): choosing the main menu's "Nintendo Wi-Fi Connection" tile
// opens this overlay instead of the game's Wi-Fi flow (Nintendo WFC is gone). It hosts / lists / joins Steam
// lobbies through pm_net (net/lobby_client.h). On GO the session is armed in this running game
// (session::Arm): both players then pick in Group > Brawl as P1 and the match runs online (MatchSetup at
// scMelee takes the picks). Drawn with Aurora's Dear ImGui between begin/end frame (gx_bridge Present).
// While it is open the guest's pads read neutral.
#include "lobby_client.h"
#include <imgui.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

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
    constexpr ImGuiConfigFlags kNav = ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags = g_open ? io.ConfigFlags | kNav : io.ConfigFlags & ~kNav;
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
            if (ImGui::Button("OK") || !keep || ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
                g_open = false;
            ImGui::End();
            return;
        }
#ifdef _WIN32
        using S = net::LobbyClient;
        S& c = g_client;
        ImGui::TextWrapped("1 vs 1 rollback netplay over Steam. Both players need the same build. B or Esc closes.");
        ImGui::Separator();
        if (c.state == S::Off)
        {
            if (ImGui::Button("Connect to Steam"))
                c.Start(Root() / "runtime" / "build" / "pm_net.exe", Root() / "logs" / "pm_net.log");
        }
        else if (c.state == S::Starting)
            ImGui::TextUnformatted("Starting Steam...");
        else
        {
            ImGui::Text("Signed in as %s", c.me.c_str());
            if (c.state == S::Ready)
            {
                if (ImGui::Button("Host a lobby"))
                    c.Host();
                ImGui::SameLine();
                ImGui::BeginDisabled(c.listing);
                if (ImGui::Button(c.listing ? "Searching..." : "Refresh"))
                    c.Refresh();
                ImGui::EndDisabled();
                ImGui::BeginChild("##lobbies", ImVec2(0, 200 * s), ImGuiChildFlags_Borders);
                if (c.lobbies.empty() && !c.listing)
                    ImGui::TextDisabled("No open lobbies for this game and version. Both players need the same Project Nexus version (Updates...).");
                for (const S::Lobby& l : c.lobbies)
                {
                    ImGui::PushID(l.id.c_str());
                    ImGui::BeginDisabled(l.players >= 2 || l.started);
                    if (ImGui::Button("Join"))
                        c.Join(l.id);
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    if (ImGui::Button("Watch"))
                        c.Watch(l.id);
                    ImGui::SameLine();
                    ImGui::Text("%s  (%d/2)%s", l.name.c_str(), l.players, l.started ? "  in match" : "");
                    ImGui::PopID();
                }
                ImGui::EndChild();
            }
            else
            {
                if (c.state == S::Hosting && c.watchers > 0)
                    ImGui::Text("%d watching", c.watchers);
                if (c.state == S::Hosting)
                {
                    ImGui::BeginDisabled(c.peerName.empty());
                    if (ImGui::Button("Start match"))
                        c.StartMatch();
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                }
                if (ImGui::Button("Leave lobby"))
                    c.Leave();
            }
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
    ImGui::End();
    if (!keep || ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
        g_open = false; // the lobby stays (reopen from the Wi-Fi tile)
}
} // namespace online
