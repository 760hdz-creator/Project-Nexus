# Online: rollback netplay, lobbies, spectating (vanilla Brawl, Project+, REX)

Decided 2026-11-11 (user): our own rollback netplay in all three builds, set up like the TTT2 recomp's online
(C:\ttt2, the user's project): Steam P2P (app 480) with a loopback transport for tests, an Online / Lobbies
tab, and live spectating. Brawl Online (Dolphin fork + brawlonline.net) is not joined; its rollback memory
notes (`Sys/Rollback/gp-v*.json` in its installer) are read as reference for which Brawl state a rewind must
cover (facts about the game, not code).

## Pieces (TTT2 file -> Project M)
| Piece | TTT2 | Project M |
|---|---|---|
| Transport: whole packets to a peer id, reliable/unreliable | kernel/net_transport.{h,cpp} | runtime/src/net/transport.* |
| Steam backend: SteamNetworkingMessages over Valve relays, peer = SteamID, app 480, SDK delay-loaded | kernel/steam_net.cpp | runtime/src/net/steam.* (SDK user-supplied, not in git) |
| Loopback backend: UDP 127.0.0.1, port 28100+n, for several instances on one PC | net_transport.cpp | same |
| Lobbies: host-authoritative, list via Steam lobby metadata (game, build hash, state) | kernel/lounge.* | runtime/src/net/lobby.* + launcher Online tab |
| Rollback core: per-frame snapshot of the written pages, rewind, re-simulate, sync test | kernel/rollback.cpp | runtime/src/net/rollback.* |
| Session: input exchange, delay, prediction, rollback trigger | kernel/rollback_session.cpp | runtime/src/net/session.* |
| Spectating | (planned there) | input relay, see below |

## Rollback in Brawl (the hard part)
- Frame = one gfApplication main loop pass (task scheduler process, then draw, then VIWaitForRetrace). The
  snapshot point is the pass's start on the main thread: a fixed point, so no fiber stack holds fight state.
- State = guest RAM pages written during the previous frame (hot set, learned like TTT2: write tracking over
  MEM1/MEM2), minus words written only outside the update (frame buffer bookkeeping, GX FIFO, VI/GX callback
  state: Brawl Online gp-v29 notes the same set). Thread stacks/OSThread blocks of other guest threads stay
  out; sessions start after loads (no DVD/ARC work in flight inside the rewind window).
- Re-simulated frames skip the draw (GX output dropped), like TTT2 (`resim`), and sound starts are muted.
- RNG: Brawl has mtRand objects (g_mtRand, g_mtRandOther, libc rand): part of the set; draw-side callers
  must not advance the fight's sequence (check, TTT2 found that trap).
- Determinism across PCs: same build (exe + generated code hash in the lobby), same data (disc/mod file
  hashes), host FP state fixed (csr), timebase-based values (OSGetTime seeds) replaced by the session's
  frame count during sessions. Verified by the sync test and by a two-instance checksum exchange.

## Phase 1 mechanics (decided 2026-11-11)
- Dirty pages: every guest store marks its 4 KB physical page (ppc_context.h PPC_DIRTY / PpcZero for dcbz;
  map g_ppcDirtyPages in net/rollback.cpp; host-side writers - DVD reads, HLE memcpy - mark by hand).
- Main loop (gfApplication, sub_80016F8C, loop head 800171B4): OSGetTick, gfPadSystem::updateSystem
  (8002A210, pads), inner loop 80017350 running the update sub_80017618 (gfTaskScheduler::process) n times
  (n from OSGetTick catch-up), then the draw/copy (8001789C or 80023AE4...) and the VI wait (80023C70).
- Snapshot = undo log: a shadow copy of RAM (state at the last frame start); at each frame start every dirty
  page's shadow content goes into that frame's undo record and the shadow takes the page's new content.
  Rewind to frame F: dirty pages since now <- shadow, then undo records newest -> F.
- Re-simulation is the game's own loop: rewind at the frame-start hook, then the loop runs frames F..N again
  with recorded pads (PADRead HLE serves them by frame), draw and VI wait stubbed, exactly 1 update per frame
  (OSGetTick from the frame count during sessions). No copy of the loop's control flow.
- Out of the set: thread stacks (main loop locals), GX FIFO, XFB/frame-buffer slot bookkeeping, VI/GX
  callback state, audio DMA buffers (start list from Brawl Online gp-v29 `exclude`, then learn like TTT2).

## Match flow
1. Lobby (launcher Online tab, per game card): host creates (Steam lobby, metadata game/build/state), others
   join as player or spectator. Both players ready -> launcher starts projectm.exe with the session args.
2. Both games boot and go to the CSS by script (like the regress scripts); CSS and stage picks run in
   lockstep (inputs exchanged, no rollback needed in menus); the match runs with rollback (input delay
   chosen by RTT, prediction = repeat last input).
3. Results -> back to CSS (lockstep), or leave -> lobby.

## Spectating
Spectators receive the confirmed input stream (both players' inputs per frame, after rollback settles) from
the host and run the same deterministic simulation a few frames behind; they never predict or roll back.
Join before the match (mid-match join needs a state transfer: later). Steam lobby lists matches in progress.

## Phases
1. Offline rollback core + sync test in vanilla (`PM_RB_SYNCTEST=<n>`: every 30 frames rewind n frames, run
   them again with the recorded inputs, demand the same pages). Gate: a full match with n = 1..8, no diff.
2. Two loopback instances: lockstep menus, rollback match, checksum exchange (desync detector).
3. Steam backend + lobbies + launcher Online tab.
4. Spectating (input relay).
5. Project+ and REX (Gecko/Syringe/BrawlEx state is all guest RAM; check codehandler and toggles).

## Open questions
- Steam app 480 (Spacewar), as TTT2: fine for testing; a public release would want an own AppID.
