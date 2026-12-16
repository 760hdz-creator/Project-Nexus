// Online rooms UI (docs/design_online.md "Rooms"), drawn by the launcher's Online panel and the in-game Online
// overlay from the same net::LobbyClient state. Call between ImGui::Begin/End once the client is signed in.
//   Not in a room: host (public or private), join with a code, public room list.
//   In a room: code (private), players P1-P4 (P3/P4 later), spectators, kick (host), invite friends, start / leave.
// Direct play (c.direct, netrelay/direct.inl): DrawDirect, the same screens without Steam: host with a join code,
// join with a code or an address, "Let in" for a player whose router blocks the way.
#pragma once
#include "imgui.h"
#include "lobby_client.h"
#include <cctype>
#include <cstring>

namespace net
{
inline int RoomCodeFilter(ImGuiInputTextCallbackData* d)
{
    if (!std::isalnum(d->EventChar) && d->EventChar != '-')
        return 1;
    d->EventChar = ImWchar(std::toupper(d->EventChar));
    return 0;
}

inline int DirectTargetFilter(ImGuiInputTextCallbackData* d)
{
    return std::isalnum(d->EventChar) || d->EventChar == '-' || d->EventChar == '.' || d->EventChar == ':' ? 0 : 1;
}

// Direct play: join codes or addresses, no Steam. 2-4 players, no spectators.
inline void DrawDirect(LobbyClient& c, float s)
{
    using S = LobbyClient;
    static int port = 28120;
    static char target[64] = "", letIn[64] = "";
    const ImVec4 gold(1, 0.85f, 0.4f, 1);
    if (c.state == S::Ready)
    {
        ImGui::SeparatorText("Host a room");
        ImGui::TextDisabled("You get a join code for your friends. Nothing to set up on most routers.");
        ImGui::SetNextItemWidth(110 * s);
        ImGui::InputInt("UDP port", &port, 0);
        port = port < 1024 || port > 65535 ? 28120 : port;
        ImGui::SameLine();
        if (ImGui::Button("Host room"))
            c.HostDirect(port);

        ImGui::SeparatorText("Join a room");
        ImGui::SetNextItemWidth(260 * s);
        const bool enter = ImGui::InputTextWithHint("##target", "ABCDE-12345 or 192.168.1.20", target, sizeof(target),
            ImGuiInputTextFlags_CallbackCharFilter | ImGuiInputTextFlags_EnterReturnsTrue, DirectTargetFilter);
        ImGui::SameLine();
        ImGui::BeginDisabled(!target[0] || c.directJoining);
        if (ImGui::Button(c.directJoining ? "Connecting..." : "Join") || (enter && target[0] && !c.directJoining))
            c.JoinDirect(target);
        ImGui::EndDisabled();
        if (c.directJoining)
        {
            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                c.Leave();
        }
        ImGui::TextDisabled("The host's join code, or the host's address on your network or VPN.");
        if (c.directJoining && !c.directMyCode.empty())
        {
            ImGui::Text("Your code:");
            ImGui::SameLine();
            ImGui::TextColored(gold, "%s", c.directMyCode.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Copy"))
                ImGui::SetClipboardText(c.directMyCode.c_str());
            ImGui::TextWrapped("Not getting in? Send this code to the host: they paste it under \"Let a player in\".");
        }
        return;
    }
    if (c.state != S::Hosting && c.state != S::Joined)
        return;
    const bool host = c.state == S::Hosting;
    if (host)
    {
        if (!c.roomCode.empty())
        {
            ImGui::Text("Join code:");
            ImGui::SameLine();
            ImGui::TextColored(gold, "%s", c.roomCode.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Copy"))
                ImGui::SetClipboardText(c.roomCode.c_str());
        }
        else
            ImGui::TextUnformatted("No join code (no internet address found).");
        ImGui::TextDisabled("On your own network or a VPN: %s%s", c.directLan.c_str(), c.directUpnp ? "   Router port opened (UPnP)." : "");
    }
    ImGui::SeparatorText("Players");
    const S::Member* slot[5] = {};
    for (const S::Member& m : c.members)
        if (m.slot >= 1 && m.slot <= 4)
            slot[m.slot] = &m;
    for (int p = 1; p <= 4; ++p)
    {
        ImGui::PushID(p);
        if (const S::Member* m = slot[p])
        {
            ImGui::Text("P%d  %s", p, m->name.c_str());
            if (host && p >= 2)
            {
                ImGui::SameLine();
                if (ImGui::SmallButton("Kick"))
                    c.Kick(m->id);
            }
        }
        else
            ImGui::TextDisabled("P%d  open", p);
        ImGui::PopID();
    }
    if (host && ImGui::CollapsingHeader("Let a player in (if their code cannot connect)"))
    {
        ImGui::TextDisabled("A friend who cannot get in sees a code of their own. Paste it here.");
        ImGui::SetNextItemWidth(200 * s);
        ImGui::InputTextWithHint("##letin", "their code", letIn, sizeof(letIn), ImGuiInputTextFlags_CallbackCharFilter, DirectTargetFilter);
        ImGui::SameLine();
        ImGui::BeginDisabled(!letIn[0]);
        if (ImGui::Button("Let in"))
            c.LetIn(letIn), letIn[0] = 0;
        ImGui::EndDisabled();
    }
    ImGui::Separator();
    if (host)
    {
        ImGui::BeginDisabled(c.peerName.empty());
        if (ImGui::Button("Start match"))
            c.StartMatch();
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    if (ImGui::Button(host ? "Close room" : "Leave room"))
        c.Leave();
}

// s: UI scale. Up to 4 players: P1 host, P2-P4 the first members who joined to play.
inline void DrawRooms(LobbyClient& c, float s)
{
    using S = LobbyClient;
    if (c.direct)
        return DrawDirect(c, s);
    static int privateRoom = 0;
    static char code[16] = "";
    if (c.state == S::Ready)
    {
        ImGui::SeparatorText("Host a room");
        ImGui::RadioButton("Public", &privateRoom, 0);
        ImGui::SameLine();
        ImGui::RadioButton("Private (code + invites)", &privateRoom, 1);
        ImGui::TextDisabled(privateRoom ? "Hidden from the list. Friends join with the room code or a Steam invite."
                                        : "Shows in everyone's room list (same game and Project Nexus version).");
        if (ImGui::Button(privateRoom ? "Host private room" : "Host public room"))
            c.Host(privateRoom != 0);

        ImGui::SeparatorText("Join with a code");
        ImGui::SetNextItemWidth(140 * s);
        const bool enter = ImGui::InputTextWithHint("##code", "ABC-DEF", code, sizeof(code),
            ImGuiInputTextFlags_CallbackCharFilter | ImGuiInputTextFlags_EnterReturnsTrue, RoomCodeFilter);
        ImGui::SameLine();
        size_t len = 0;
        for (const char* p = code; *p; ++p)
            len += *p != '-';
        ImGui::BeginDisabled(len != 6);
        if (ImGui::Button("Join room") || (enter && len == 6))
            c.JoinCode(code);
        ImGui::EndDisabled();

        ImGui::SeparatorText("Public rooms");
        ImGui::BeginDisabled(c.listing);
        if (ImGui::Button(c.listing ? "Searching..." : "Refresh"))
            c.Refresh();
        ImGui::EndDisabled();
        ImGui::BeginChild("##lobbies", ImVec2(0, 150 * s), ImGuiChildFlags_Borders);
        if (c.lobbies.empty() && !c.listing)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("No public rooms for this game and version. Host one, or join a friend's with a code.");
            ImGui::PopStyleColor();
        }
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
        return;
    }
    if (c.state != S::Hosting && c.state != S::Joined)
        return;

    // ---- Room screen ----
    const bool host = c.state == S::Hosting;
    if (c.roomPrivate)
    {
        const std::string shown = S::ShowCode(c.roomCode);
        ImGui::Text("Private room   Code:");
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1, 0.85f, 0.4f, 1), "%s", shown.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Copy"))
            ImGui::SetClipboardText(shown.c_str());
    }
    else
        ImGui::TextUnformatted("Public room");

    ImGui::SeparatorText("Players");
    const S::Member* slot[5] = {};
    for (const S::Member& m : c.members)
        if (m.slot >= 1 && m.slot <= 4)
            slot[m.slot] = &m;
    for (int p = 1; p <= 4; ++p)
    {
        ImGui::PushID(p);
        if (const S::Member* m = slot[p])
        {
            ImGui::Text("P%d  %s%s", p, m->name.c_str(), p == 1 ? "  (host)" : "");
            if (host && p >= 2)
            {
                ImGui::SameLine();
                if (ImGui::SmallButton("Kick"))
                    c.Kick(m->id);
            }
        }
        else
            ImGui::TextDisabled("P%d  open", p);
        ImGui::PopID();
    }
    int watchers = 0;
    for (const S::Member& m : c.members)
        watchers += m.slot == 0;
    if (watchers)
    {
        ImGui::SeparatorText("Watching");
        for (const S::Member& m : c.members)
            if (m.slot == 0)
            {
                ImGui::PushID(m.id.c_str());
                ImGui::TextUnformatted(m.name.c_str());
                if (host)
                {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Kick"))
                        c.Kick(m.id);
                }
                ImGui::PopID();
            }
    }

    if (ImGui::CollapsingHeader("Invite friends"))
    {
        ImGui::TextDisabled("Your friend needs Project Nexus open with Online connected to Steam to get the invite.");
        ImGui::BeginDisabled(c.friendsLoading);
        if (ImGui::SmallButton(c.friends.empty() ? "Show online friends" : "Refresh"))
            c.LoadFriends();
        ImGui::EndDisabled();
        ImGui::BeginChild("##friends", ImVec2(0, 120 * s), ImGuiChildFlags_Borders);
        if (c.friends.empty() && !c.friendsLoading)
            ImGui::TextDisabled("No friends online (or not loaded yet).");
        for (const S::Friend& f : c.friends)
        {
            ImGui::PushID(f.id.c_str());
            if (ImGui::SmallButton("Invite"))
                c.InviteTo(f.id, f.name);
            ImGui::SameLine();
            ImGui::Text("%s%s", f.name.c_str(), f.inApp ? "  (Project Nexus open)" : "");
            ImGui::PopID();
        }
        ImGui::EndChild();
    }

    ImGui::Separator();
    if (host)
    {
        ImGui::BeginDisabled(c.peerName.empty());
        if (ImGui::Button("Start match"))
            c.StartMatch();
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    if (ImGui::Button("Leave room"))
        c.Leave();
}
} // namespace net
