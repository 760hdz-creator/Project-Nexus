# Resume here (paused 2026-11-13 evening)

User's install: `C:\Games\Project Nexus` on **0.1.5** (Brawl/P+/REX built there). Dev tree is ahead (commits after
`f48361a` 0.1.5). Nothing released on forge/GitLab yet: user says "push" to release (forge `8gramlabs/Project-Nexus`
+ GitLab, `tea release create ... --asset dist/ProjectNexus-Setup-<ver>.exe`, see docs/design_installer.md).
Never run tests while the user's game/launcher is open (GC adapter + port 28100 are exclusive).

## Done since 0.1.5 (dev tree, not installed yet)
- Launcher no longer opens the GameCube adapter (it blocked the game) - `4a006a2`. **Install this first**: the user's
  GC adapter still fails until their launcher.exe is replaced (user must close game + launcher).
- False DESYNC fixed: Sound heap not hashed (per-PC save sound setting, 90346C7C). Mixer writes a host-only delta
  (guest AX output unscaled). Two-root test (dev root host + C:\Games root joiner, sound on): in sync. - `fd37042`
- Auto-nav off for players (spectators keep it); "add a CPU" badge hidden while a match runs.
- Time sync (side ahead delays its VI retrace, sched::DelayRetrace), RTT in input messages, F2 readout
  (ping / in sync / delay / rollbacks), host pings 5x at match setup -> auto input delay, net modes:
  smooth (default, delay + 3-frame rollback), lockstep (Dolphin-style), rollback. PM_NET_LAG=60: smooth 0 rb 0 waits. - `7ec5d42`
- Launcher Online panel: Netcode + Input delay combos (settings.ini net_mode/net_delay, host's choice wins).
- Settings > Remove a game (RemoveGame in launcher.cpp: build output, generated_*, assets/<image>.*, optional mod files).
- runtime/launcher/steam_shortcut.h: Add to Steam (shortcuts.vdf binary append + grid art, Steam -shutdown/restart).
  NOT wired into the launcher UI yet (button in Settings; art: installer/art/background.jpg as _hero, logo).

## Open bug: online match 2 crashes while loading (both sides, same place)
- Multi-match: session resets at match end (g_ended=false, per-match maps cleared, g_matchNo), WaitType skips stale
  INPUT/CHECK and answers PING, RestoreLocalSetup at the next scSelctCharacter (fresh gg+8 / gg+0x10 pointers).
- Repro (two roots, ~6 min): host `runtime/build_pplus/projectm.exe`, joiner copy at
  `C:\Games\Project Nexus\runtime\build_pplus\projectm_nettest.exe`, scripts tools/regress/net_pplus_{host,join}_multi.script
  (match 1 quit via pause + L+R+A+START at scMelee#1@1500), env PM_WATCHDOG=420 PM_AUTOPRESS=1 PM_NET_LAG=20.
- Result: match 1 in sync, results, CSS 2, match setup 2 OK, then C0000005 in fn_8018CBF4 (read 81D16CB4) or
  changeMaterialTex__8MuObject (read 00000014), stacks via fn_800E25A8/fn_800E244C/fn_800DC824 (HUD/melee setup),
  BEFORE the session's start sync. Suspects: RestoreLocalSetup writing records into a live CSS (try restoring only
  bytes 1/7 of record 2, or not restoring and instead fixing the CSS "P2 human without pad" state), or something in
  match-2 MatchSetup (sel copy). Test offline P+ two matches first to rule out the script path.

## Queue (user asks, in order)
1. Fix match-2 crash; Leave session in game (overlay button: disarm, pm_net leave) + launcher.
2. Private lobbies + Steam invites (pattern: C:\ttt2\port\src\runtime\kernel\steam_net.cpp: friends list,
   InviteUserToLobby, LobbyInvite_t / GameLobbyJoinRequested_t in pm_net; invitee needs Online panel connected).
3. REX: on-screen Online button on main menu / VS CSS that opens the overlay (REX has no Wi-Fi tile).
4. Wire Add to Steam button; installer/launcher polish.
5. Release 0.1.6 (bump VERSION, package, ISCC, install to C:\Games, rebuild 3 games there, regress 12/12).
- Also pending: REX controller-settings crash (no log on this PC; ask friend's Collect logs), start-of-match stutter
  (re-check with F2 readout on a real session).
