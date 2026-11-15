// Online rooms UI (docs/design_online.md "Rooms"), drawn by the launcher's Online panel and the in-game Online
// overlay from the same net::LobbyClient state. Call between ImGui::Begin/End once the client is signed in.
//   Not in a room: host (public or private), join with a code, public room list.
//   In a room: code (private), players P1-P4 (P3/P4 later), spectators, kick (host), invite friends, start / leave.
#pragma once
#ifdef _WIN32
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

// s: UI scale. maxPlayers: playing slots in a room today (2; P3/P4 show as coming later).
inline void DrawRooms(LobbyClient& c, float s)
{
    using S = LobbyClient;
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
    const S::Member* slot[3] = {};
    for (const S::Member& m : c.members)
        if (m.slot == 1 || m.slot == 2)
            slot[m.slot] = &m;
    for (int p = 1; p <= 4; ++p)
    {
        ImGui::PushID(p);
        if (p > 2)
            ImGui::TextDisabled("P%d  (3-4 players: coming later)", p);
        else if (const S::Member* m = slot[p])
        {
            ImGui::Text("P%d  %s%s", p, m->name.c_str(), p == 1 ? "  (host)" : "");
            if (host && p == 2)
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
#endif
