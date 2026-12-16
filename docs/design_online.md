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

## Sync-test findings (2026-11-11, vanilla match, PM_RB_SYNCTEST=1, PM_NO_AX=1)
Tooling: `PM_RB_SYNCTEST=<n> PM_RB_FROM=<frame> PM_RB_EVERY=<k>` (net/rollback.cpp), `PM_PERF=1` (busy share
per 600 retraces), `PM_NO_AX=1` (no AX frames at all: test only, isolates audio state).
- Cost: a match takes ~4.2 ms of host time per 16.7 ms frame (25 %) with dirty-page tracking on, so tracking
  overhead does not matter.
- Update passes per frame stay equal on replay (fn_80017618 counted per frame; never mismatched).
- Guest time in frame mode (timebase.cpp): start + frame * 1013514 ticks + 64 ticks per read, counted per
  guest thread (OS current thread 0x800000E4), with no step inside scheduler Pump (interrupt work). A single
  global read counter let woken threads shift the main thread's reads, which caused float LSB drift across
  fighter state.
- Main thread registers: loop locals live in r14-r31 of the host ctx. Each frame record keeps the ctx at the
  frame start (updateSystem from 800171D0) and a rewind restores it. Without this, one flag in the
  sora_scene replay-record ring (0x913xxxxx, written by fn_8004B9CC from fn_1_16BDC) alternated each test.
  It is still set (0x80) on replay and clear in the original: OPEN.
- VIGetRetraceCount is only called from OSFatal (no game input). It keeps a rewindable offset anyway.
- Audio: AX frames (every 3 ms, wall clock) write 0x8049xxxx voice state, 0x804E4000-0x804E8000 and MEM2
  0x90DFF000-0x90E0F000. With PM_NO_AX these diffs disappear. Audio belongs out of the set, or AX frames
  must run in lockstep with game frames.
- HANG (decided the design): rewinding "all written MEM1/MEM2 minus thread stacks" partially rewinds OS
  linked structures. The alarm queue linked 804C1D08 (bss) and 805BACC0 (main stack), and after a rewind
  the queue was a cycle, so InsertAlarm looped inside DecrementerExceptionCallback (timing dependent).
  Rule: never partially rewind a linked structure.
- DECISION: an allowlist like Brawl Online gp-v29 (facts read from its JSON, no code), not a denylist.
  The set is 41 named gfHeapManager heaps (System, Effect, Fighter1-4Instance, FighterTechqniq,
  StageInstance, ItemInstance, WeaponInstance, EnemyInstance, Physics, InfoInstance, GameGlobal,
  GlobalMode, FighterEffect, Fighter1-4Resoruce(2), StageResoruce, IteamResource, PokemonResource,
  AssistFigureResource, ItemExtraResource, WiiPad, Replay, Tmp, MenuInstance, OverlayFighter1-4,
  FighterKirbyResource1-3, CommonResource), plus REL .data/.bss, the sound heaps and the nw4r sound group
  table, plus about 60 learned DOL/main-stack ranges (RNGs g_mtRand 805A00B8, g_mtRandOther 805A0420,
  libc rand 8059FF58; gfPadSystem 805BAF04/805BB608; gfTaskScheduler 805B8A00; main stack above the loop
  805B4E80+0x2E0; camera, slow manager, effect system 8049EDD8+0x5068, gfModuleManager, file IO manager,
  OS module list 800030C8). It excludes the GX FIFO tail 80611F40, gfFrameBuffer slot bookkeeping
  805B5034+0x20 (written by the GX draw-done and VI callbacks; rewinding it froze the game) and the nw4r::ef
  draw strategies 804A3E90. OS/SDK state (alarms, threads, queues) is never in the set.
- RESULT (allowlist in net/rollback.cpp): heaps by name come from a gfHeapManager::createHeap hook (the heap
  object's +4 = start, +8 = end); REL .data/.bss = every non-code section home (hle/os_module.cpp
  ForEachRelDataSection; homes 0x82000000-0x84000000 are now in the shadow); gp-v29 add/exclude ranges
  (the P+ entries only under PM_PPLUS). Host-side writers mark the dirty map (mem::MarkDirty, also in
  mem::Write16/32): LC DMA, DVD/IOS/SD reads, module resets, pad fill and the replayed pads. Without the LC
  marks, MenuInstance floats written through the locked cache (fn_801A4204) were never rewound.
  Vanilla match: n=1 28/28 clean with audio on (PM_NO_AX not needed: AX state is outside the set); n=8
  38/39 (PM_NO_AX). The few hits are 1-2 byte counters in MenuInstance (8154C1A6, 8154E4D2) near the match
  start: OPEN. The sora_scene ring bit is gone (its heap is in the set now).
- Not in the set yet: the sound heaps and the nw4r sound group table (gp-v29 has both; sounds started in
  re-simulated frames are a later step).
- RESIM (2026-11-12): re-simulated frames run the render pass's CPU side (it writes set state: camera and
  projection data at 0x804A9A80, gfApplication fields) but skip fn_80023AE4 (display copy + VI wait), and
  the FIFO is cut back to its size at the pass's entry. The pass copies first and draws its scene after,
  so the FIFO already holds the last real frame's scene: clearing all of it presented an empty frame
  (visible flicker). Timebase reads inside fn_80023AE4 don't step the main thread's counter
  (timebase::g_frozenThread). The thread key had been read big-endian, so the freeze never matched.
  Word exclusions kept through a rewind: gfApplication retrace count 805B5014 (VI callback),
  gfFrameBuffer time stamps 805B5070+0x38. Main stack range starts at the frame-start sp 805B4EF0
  (below it is dead scratch). Update passes: the loop runs clamp(gfPadSystem+48, 1, 3), and +48 counts
  retraces (wall clock), so while rollback is active it is forced to 1 after updateSystem.
  Vanilla match sync test with resim: n=1 39/39, n=8 39/39 clean.
- Full-match sync test (n=8, every 30): 226/239 clean, then a rollback-only crash at match end (null read in
  fn_802F0AE4 from sora_scene) while the results scene loaded. Rule now: no rewind into a window with async
  I/O (sched::IoCount changed or replies pending; "skipped for I/O" in the [rb] line). Remaining hits are
  handle-like values 0x80000004 vs 0x80000005 (sound/effect handles from counters outside the set: the
  sound heaps step).
- Same-input runs differ (PM_RB_HASH dumps, 2 Marios on FD, P2 forced human): about 3000 of 13187 set
  pages, mostly menu/resource heaps that overlap set heaps (leftover menu data), plus r18/r27/f27.
  Determinism from boot is out of reach (RNG seeds from boot time, load timing), so PHASE 2 SYNCS STATE
  AT SESSION START: barrier at an scMelee frame, the client sends set page hashes, and the host sends the
  differing pages, main registers and its time base.
- Test switches: pad script "P<n>/" entries (port n), PM_FORCE_HUMAN=<player>[,..] and
  PM_FORCE_STAGE=<srStageKind> (gmGlobalModeMelee +0x1A; 2 = Final Destination), PM_FORCE_SLOT=1=0
  (P2 Mario), PM_RB_HASH=[<scene>[#n]@]<reads> + PM_RB_HASH_OUT.

## Loopback session findings (2026-11-12)
Test: `sh tools/net_test.sh 90 PM_NET_DELAY=0 PM_NET_LAG=100` (PM_NET_LAG holds every received message
that long: rollbacks of 6-8 frames). `NET_DUMP=1` keeps the masked set per checkpoint in memory and writes
`<prefix>.<frame>.raw` (+ full `.mem1`/`.mem2` on the first one) when a checkpoint desyncs;
`python -I tools/net_rawdiff.py host.raw join.raw <log with PM_RB_HEAPS=1>` lists differing words by heap.
- Checksums: the side running ahead never had every remote input at a checkpoint's start, so it never
  hashed. Now each checkpoint is hashed at its frame start (live or re-simulated: rollback.cpp calls
  session::AtFrameStart) and sent once every earlier remote input is in and no rewind before it is pending.
- Task ids: item objects hold gfTask ids 0x8000000N from TaskIdCounter / gUnk8059c66c (.sdata 8059C668),
  outside the set, so each rolled-back frame advanced them (off by 1-3). Also fn_80010D5C's id counter
  8059C428 (off by 3 in item objects). All three are in the set now. Found by scanning both MEM1/MEM2 dumps
  for words outside the set whose difference matches the diff in the set.
- Start sync: the joiner crashed on set objects pointing into heaps outside the set (InfoResource) and into
  the nw4r::ef draw strategies (804A3E90, out of the rewind set). The start sync now sends every named heap
  except Sound, Thread, RenderFifo, Network and CopyFB, plus that block (15121 pages hashed, ~2-3k sent).
- I/O: mid-match async I/O is only music streaming (A01.brstm reads into 804D9060). Session rollbacks cross
  it often (`spans I/O` lines). The sync test with `PM_RB_IGNORE_IO=1` (rewinds across I/O too), n=8 with
  PM_RB_ALT: 129/129 clean, so crossing it is not the remaining issue.
- Result: 8 of 10 started sessions fully in sync to the end of the run. The others differ in one word per
  checkpoint, no gameplay heap: Tmp 8105DBCC (per-frame scratch, collision query from fn_80116F98 ->
  fn_80041978) and System 8062314C (no guest write after retrace 1700 seen by PM_WATCH_ADDR). OPEN.
- Runs that never start a session are not netcode: the joiner's CSS script misses a slot, or the joiner
  hangs in Aurora wait_for_gpu_progress (Dawn, several instances).

## Test reliability (2026-11-12)
- Two D3D12 instances on one PC: the joiner's Aurora render worker stalls (acquire_frame_slot waits forever,
  worker not idle). `PM_GFX_BACKEND=vulkan` on the joiner (net_test.sh default, `JOIN_BACKEND=` overrides).
- CSS script flake: a second, scene-relative pass (`scSelctCharacter#1@996..1476`) repeats the picks when the
  first one missed. Every entry needs its scene prefix: a bare `@t` parses as an absolute read.
- Desync rule: one differing checkpoint is logged as "checkpoint differs"; DESYNC = two in a row. The
  remaining single diffs (Tmp 8105DBCC 007D0000 vs 007A0000) heal by the next checkpoint: dead scratch.
- Result: 13/13 runs started, 0 DESYNC, 1 single differing checkpoint.

## Phase 3: Steam relay, lobbies, launcher Online panel (2026-11-12, Steam hop UNVERIFIED)
- Steam never loads into the game or the launcher. TTT2 measured that SteamAPI as app 480 hides every
  controller from the process that initialises it. Steam lives in `pm_net.exe` (runtime/netrelay/relay.cpp,
  CMake target pm_net), a leaf process that starts nothing.
- The game is unchanged: its TCP transport talks to pm_net on 127.0.0.1:28100. pm_net is a byte pipe: TCP
  reads go out as reliable SteamNetworkingMessages of at most 64 KB on channel 0 (ordered), so the game's
  frames pass whole and the multi-MB start sync is split for free. Send rate is set to 1-8 MB/s (the default
  256 KB/s would take ~40 s for the start sync). Relay-only: ICE off, as in TTT2.
- Modes: `--game-listen|--game-connect <port>` plus `--peer-steam <id>|--peer-steam-any|--peer-listen|
  --peer-connect <port>`. `--control <port>`: lobbies for the launcher, one text line per command/event (protocol
  in relay.cpp). Lobby data "pm" = `<game id>:<FNV-64 of projectm.exe>`, so only identical builds list each other.
  On START the host sets lobby data "start" = its SteamID. Each side gets "GO host|join <peer>", and the
  launcher starts the game with PM_NET=host|join, PM_NET_PORT=28100.
- SDK: Steamworks public/ + redistributable_bin/ in external/steamworks (copied from the user's TTT2 SDK, not
  in git). steam_api64.dll is delay-loaded and copied next to pm_net.exe. Without the SDK, pm_net is TCP-only.
- In-game Online menu (user's choice, 2026-11-12; replaces a first launcher panel): in muMenuMain, A on the
  "Nintendo Wi-Fi Connection" tile is swallowed in PADRead (hle/pad.cpp OnlineMenuPads) and opens an ImGui
  overlay (net/online_overlay.cpp, drawn in gx_bridge Present before aurora_end_frame; guest pads read neutral
  while it is open). Top-menu cursor: 815313A0 (mirror 815250C0) = 0 Group, 1 Solo, 2 Wi-Fi, found by RAM dump
  diffs; vanilla only (P+/REX addresses not checked). The overlay starts pm_net --control through
  net/lobby_client.h: Connect, Host, lobby list + Join, Start match, Leave; friend "Join Game" invites join
  directly. GO -> session::Arm(host|join); a badge says "Group > Brawl, pick as P1 and add a CPU".
- Launcher too (user, 2026-11-12: both): "Online..." next to Fullscreen opens the same lobby UI on the same
  client (net/lobby_client.h), for any version (P+/REX included, whose in-game hook is not done). GO starts the
  selected version with PM_NET=host|join; the game then shows the armed badge, and its Wi-Fi tile only shows
  that message (no second lobby).
- Sound-derived word: System 8062314C is written by sora_melee fn_27_110540 (via fn_27_130808/fn_27_12FE9C from
  gfTaskScheduler::process) with a value read from the Sound heap (r5 9034E4C8), which is out of the set and
  differs per instance. With the two-in-a-row rule it made every run DESYNC from ~frame 360-1440. It is now
  in kExcludeWords (vanilla). The real fix is the sound heaps step.
- Picks (net/session.cpp MatchSetup, called as scMelee starts, before any load): each player picks on its own
  CSS with its pad as P1. The joiner sends its port-1 record (gmGlobalModeMelee +0x98, 0x5C bytes). The host
  makes it port 2's human and sends its gmGlobalModeMelee head (0x208 bytes: rules, stage +0x1A, 4 records).
  The joiner copies that head and the gmSelCharData copy (+0xB8). The transport now connects here, not at the
  session barrier.
- Tests: `RELAY=1 sh tools/net_test.sh` runs both games through two pm_net relays with a TCP peer link (the
  Steam path with the link swapped). The real Steam hop needs two PCs/accounts: not tested yet.

## Project+ and REX sessions (2026-11-12)
- Menu cursor (RAM diffs with the script token `DUMP`, hle/pad.cpp: MEM1 to `<PM_RAMDUMP>.<n>`): P+ and REX
  keep the top-menu cursor at 81531020 (8153105C = cursor + 1). P+: 0 Versus, 1 Solo, 2 Play Online, 3 Vault,
  4 Options, 5 Data; A on Play Online opens the overlay (hle/pad.cpp OnlineMenuPads). REX has no online tile
  (Versus, Solo, Vault, Options, Data): REX sessions start from the launcher's Online panel. The overlay
  text says "Versus" instead of "Group > Brawl" in both mods.
- Loopback: `BUILD=build_pplus|build_rex sh tools/net_test.sh` (scripts tools/regress/net_<pplus|rex>_*.script:
  the regress CSS picks, a retry pass 1300 reads later, the vanilla scMelee inputs). P+ worked unchanged.
- REX DESYNCs were all in one System object: 80623148..80623157, 4 sound handle ids (counter << 8 | slot;
  vanilla's 8062314C was one of them). The id counter lives in the Sound heap, out of the set, and
  re-simulated frames advance it. The array is in kExcludeWords for every build until the sound heaps step.
  One more id of that form sits in the P+ code variables at 935F0938 (excluded under PM_PPLUS).
- Desync checksums skip the Tmp heap (it is still rewound): its stale stack bytes (8105C38C REX, 8105DBCC
  vanilla) differed two checkpoints in a row in REX, then healed.
- Result after the exclusions (lag 100 ms, no delay): REX 2 of 3 runs clean through the match. The third
  diverged only at the session end (file IO 805BF370, match-exit loads). One run had a single healed diff at
  System 80614AF4, another handle id. These ids sit in many objects, so the real fix is the Sound heap id
  counter in the set (sound heaps step). P+ 7/7 started sessions in sync. Vanilla 1/1 started in sync.
  Runs that never start are the CSS scripts missing a pick.

## Auto-nav to the character select (2026-11-12)
- After GO in the overlay, or a launcher-armed start (PM_NET), hle/pad.cpp OnlineAutoNav drives port 1 to
  scSelctCharacter: A through the boot/title scenes, top menu to tile 0 (UP, LEFT if UP does not move it), A on
  the submenu target. It presses only after 60 reads with no real button input (one press per 60 reads), and
  it stops for good at the first scSelctCharacter/scMelee or when the session is disarmed.
- Vanilla: 815313A0 also holds the Group submenu cursor: opens on 6 = Brawl (-> sqVsMelee); 9 is the tile
  above/below it (-> sqQuMelee, scQMSetting). P+ boots straight to CSS (sqBoot -> sqVsMelee). REX: Versus, then
  FIGHT is preselected (cursor 81531020 = 6).
- Off when PM_INPUT_SCRIPT is set (net tests drive the menus) unless PM_AUTONAV=1; PM_AUTONAV=0 disables it.
  PM_AUTONAV_LOG=1 prints each top/sub menu cursor change in muMenuMain.

## Sound handle id counter (2026-11-12)
- sndSystem::playSE (800742B0) returns lbl_805A01D4 (adds 0x100 per start, masked 0x7FFFFF00) + the voice slot
  (sndSystem+724 + slot*32: handle, id at +728). r13 = 805A4420. The counter was outside the set, so re-simulated
  frames advanced it (the high bits of the ids differed). It is now in kAdd (granule 805A01C0; the granule's other
  sound bytes are kExcludeWords, so they keep their live value) and in the start sync.
- Not hashed: a slot is free once nw4r detaches its handle on the sound thread, which runs on wall-clock AX ticks
  and is never re-simulated. So the slot byte, and through isPlay branches sometimes one extra start, differ
  between runs. Sync test n=8 PM_RB_ALT, exclusions off: 232/239 clean, 6 diffs only in the slot byte, 1 a
  counter step. The handle-id words (kSoundIdWords) stay excluded; PM_RB_SOUND_EXCL=0 drops them (diagnostic).
- Net gate (lag 100, delay 0): REX 3/3 in sync (1 healed single diff at 1560), P+ 23/0, vanilla 36/0.
- Real fix: Sound heap + AX voice state in the set and audio frame-locked (the full sound step).

## Spectating (2026-11-12, loopback; Steam path not done)
- `PM_NET=spectate` (PM_NET_ADDR, PM_NET_SPEC_PORT, default PM_NET_PORT + 10 = 28110). The host listens for
  spectators from its MatchSetup on (net::SpecServe: acceptor thread, per-spectator reader + writer thread and
  send queue, so a slow or dead spectator never blocks the players' game thread).
- A spectator gets the match head (MSG_MELEE) when it connects (or once the host has it), loads the match like
  the joiner, and at its own barrier sends its page hashes. The host answers from its stored session START
  state (taken in Begin before frame 0: start-sync pages, registers, time base, retrace count, locked cache),
  not from its live state: the start sync is only proven between instances at the same point after the same
  load (live state can point into Sound/Thread allocations made later). Then it streams the confirmed input
  log from frame 0 (MSG_SPEC_INPUT: frame, port 1 pad, port 2 pad; an entry is logged once both inputs are
  final). A late spectator simply watches from the start, further behind.
- The spectator never predicts or rolls back: each frame start waits (presenting) for that frame's entry.
  Frame 0 has no BeforeFrame, so Begin fetches its entry (missing it let the script pad leak in: desync from
  frame 1). Host, joiner and spectator write the PADRead status through one function (WritePads).
- Match end: the host's log only holds frames with a final remote input (up to kMaxAhead behind). When the
  host's session ends at frame E it logs the remaining frames as it simulated them (g_used), then sends
  MSG_SPEC_END(E); the spectator stops waiting at E. Full match (lag 100): spectator left scMelee at frame 7440
  with the players, 62/62 checkpoints in sync.
- Gate: the spectator sends each checkpoint hash at once (its frames are final); the host compares it with its
  final hash: "[net] spectator <id> frame N in sync" / "spectator <id> DESYNC".
- Test: `SPEC=1 sh tools/net_test.sh` (SPEC_DELAY=<s> late start, SPEC_BACKEND default null). Results: vanilla
  null 37/37, vulkan 36/36 + 37/37, SPEC_DELAY=20 with PM_NET_LAG=100 28/28 (rest after the host exited), P+
  lag 23/23 x2, REX lag 16/16. No player-side regressions (host/joiner 0 DESYNC in all runs).
- Steam path (UNVERIFIED: needs 3 PCs/accounts): spectator streams use Steam channel 1. The host's pm_net
  (`--spec-game 28110`, set by GO host) accepts session requests from lobby members and opens one game
  connection to 28110 per Steam user sending on channel 1. A spectator's pm_net (`--spectate`, GO spectate)
  listens on 28110 for its game and talks to the host on channel 1. `--spec-listen <port>` = TCP spectators
  for tests; like a Steam user, a TCP spectator's game connection opens on its first data, so the spectator
  game sends MSG_SPEC_HELLO right after connecting (it would otherwise wait for MSG_MELEE forever).
- Spectator auto-nav (2026-11-12, hle/pad.cpp SpectatorPicks): once armed as spectator the auto-nav goes on
  past the CSS: any pick works because MatchSetup copies the host's whole match head at scMelee. CSS and stage
  select replay the net test scripts' pick sequences (P+/REX: corner moves from read 300, period 1300; vanilla:
  A, add CPU, START from read 150, period 600; stage select A, A, START from read 300, period 300), repeated until
  the scene changes, and only after 60 reads without real input. Test `SPEC=1 SPEC_NAV=1 sh tools/net_test.sh`
  (spectator without script/autopress/forced picks): vanilla 55/55, P+ 73/73, REX 66/66 host-side compares.
  `RELAY=1 SPEC=1 sh tools/net_test.sh` (spectator game 28111 -> its pm_net -> TCP 28210 -> host pm_net ->
  host game 28110): 36/36 in sync; plain RELAY=1 37/37.
- Bandwidth (not measured): a spectator's start state is ~10 MB from the host's uplink at up to the global
  8 MB/s send rate; on a slow home upload it could delay the players' inputs for a few seconds. A lower
  per-connection rate for spectator links would fix that.
- Lobby: 10 members; JOIN or WATCH; each member sets member data role = play|watch, the host reports PEER /
  WATCHER and keeps lobby data "players"; START picks the first "play" member (lobby data "player") and
  leaves the lobby joinable. Only that member goes GO join; any other member (watcher, a second player, a
  friend invite into a started lobby) goes GO spectate. UI (overlay + launcher): Join / Watch per
  lobby, "(n/2) in match", "n watching". GO spectate -> session::Arm(3) / PM_NET=spectate.
- Open: a spectator still walks through the CSS and stage select to reach scMelee (auto-nav stops at the
  CSS; any pick works, MatchSetup takes the host's head), a spectator arriving after the host's session
  ended gets nothing, no catch-up (a late spectator stays behind by its join time).


## Sound step: frame-locked AX + sound state in the set (2026-11-13)
- While rollback runs (sessions, sync tests) the scheduler's wall-clock AX frames are off. At the start of
  frame f+1, before its record is collected, `RunSoundFrame` (net/rollback.cpp) runs:
  1. Deferred replies (sched::RunDeferred), each followed by an OSYieldThread so woken higher-priority threads run.
     A live frame got them in its VI wait; a re-simulated frame has no VI wait, so they must run here, before the AX
     frames, or the stream data arrives at a different tick.
  2. `audio::TicksForFrame(f)` AX frames (floor((f+1)*1013514/182250) - floor(f*1013514/182250), 5 or 6), each
     followed by a yield, so the nw4r sound thread (prio 4) runs its frame and blocks again.
  3. The deferred drain again (the TaskThread's stream reads issued during the ticks).
  Afterwards every sound-side thread rests at its loop top, so thread stacks hold no state at the snapshot.
  Re-simulated frames are muted (audio::mute skips the SDL submit).
- Set additions (all builds; vanilla DOL addresses, also P+/REX): the Sound heap; AX state 80497F00+0x5D00 (voice
  PBs), 8049ED60, nw4r object 804C2340+0x16970 (holds the task/sound thread stacks, excluded below), sound thread
  queue + stream DVD staging buffer 804D8FD8+0x40A8 (reads land at 804D9060), task thread queues 804DD080, AX voice
  priority stacks 804E4840+0x120, AX aux/output buffers 804E4960-804E8940 (aux A at 804E4960 is read but never
  written in a match: a stale buffer that differed between peers), AX .sbss 805A0A20+0x120, 804C1C80, 8059E960.
  Every non-main guest thread's OSThread (0x318) and stack (+0x304/+0x308) is excluded by walking the OS active
  thread list in BuildSet. "Sound" left kNotSynced (start sync sends it). The sound handle-id exclusions
  (kSoundIdWords, 805A01C0/805A01D8 words) are gone; PM_RB_SOUND_EXCL=1 brings the ids back (diagnostic).
- Wall-clock writers kept out: 805A08C0-805A08D8 (rewritten in every VI wait), OS words, __DVDThreadQueue. The nw4r
  RemoteSpeakerManager alarm (fn_801C2D8C, 6.7 ms) is off while rollback runs: it advanced AX .sbss 805A0A9C.
- Host FP mode: each PPCContext caches its MXCSR (fpscr.csr) and recompiled code only rewrites the host's when the
  cache differs, so flush-to-zero depended on which thread ran last. Now: SwitchTo loads the resumed context's csr,
  GuestCall loads the copied context's (and restores after), every rewind / start sync sets it from the restored
  context. The joiner also gets the host's locked cache in the start state (only spectators did).
- Results: single-instance PM_RB_SYNCTEST=8 PM_RB_ALT=1 PM_RB_IGNORE_IO=1 153/153 clean (vanilla match); n=1
  126/128 (Tmp scratch byte, not hashed in sessions). Loopback lag 100 delay 0, no exclusions: vanilla 37/37 x2,
  38/38 with AUDIO=1, spectators 36/36 x2; P+ players in sync 5/5 runs, spectator DESYNC in 1 of 5 runs (OPEN, not
  reproduced since); REX late-match DESYNC (input recorder ring fn_8004B8BC at 805BC020 shifted by one entry on one
  peer) also happens on the commit before this step (1 of 3 baseline runs): OPEN, not sound.
- Tools: PM_RB_SOUNDPAGES=1 (pages/granules a sound frame writes outside the set), PM_RB_VIWRITES=1 (set pages
  written during VI waits), PM_RB_THREADS=1 (excluded thread stacks), PM_RB_SNDLOG=1|2 (per-frame/per-tick sound
  hashes over set bytes, original vs replay or peer vs peer), PM_AX_AUXLOG=1 (aux/PB/output buffer addresses).

## Shared character select (2026-11-14, default in all builds; PM_NET_CSS=0 = old per-side picks)
- Why: the old flow (each side picks alone as P1, adds a CPU as P2, MatchSetup swaps the pick in) failed for REX
  tests: its CSS script missed about half the time per instance, so two instances rarely both reached scMelee.
  The cause was pad sampling: gfPadSystem's alarm samples 0..n times per frame on the wall clock, so a scripted
  10-read stick hold moved the hand a different distance each run (and once saved Rules into the dev NAND).
- Frame lock (`menulock` in net/rollback.cpp, also PM_MENU_LOCK=1 offline): pad alarm off, one updateLow per
  main-loop frame, one update pass per frame; AX stays on the wall clock (no rollback in menus). With it the
  REX host script reached scMelee at the same read in 4/4 runs. CSS RAM in 4 runs: equal except g_mtRand
  (805A00B8 +4) and 4 cosmetic word triplets per player area (81321650 + k*0x41840, written by the REX CSS module
  sub_80693D18 at area init).
- Lockstep (net/session.cpp MenuScene/MenuPads): when an armed player session reaches scSelctCharacter or
  scSelStage, both sides link (the host waits on the CSS), the host sends {tag, g_mtRand state} (MSG_MENU_START),
  the joiner writes it, then each PADRead sends the local port-1 pad for frame f+4 (MSG_MENU_INPUT {tag, frame,
  pad}) and waits for the other side's frame f (no prediction, waits keep presenting). Pads = (host, joiner,
  unplugged, unplugged). Frames count from each scene's start and scenes carry a tag (lockstep scenes since the
  link), so loads between scenes may differ in length. A side leaving a scene sends MSG_MENU_LEAVE {tag, frames};
  the other side running past that frame logs "CSS DIVERGED" and stops the lockstep (no silent neutral input).
  WaitType skips menu messages; RestoreLocalSetup is off (both sides hold the same setup).
- MatchSetup in shared mode: the joiner sends its port-2 record, the host only compares it ("CSS DIVERGED: the
  joiner's port 2 record differs") and sends its head as before; scMelee keeps the barrier + start state sync.
- REX quirk: the P2 hand ignores the stick until P2 presses a button (A wakes it; P1 starts awake). Two hands in
  the same corner also broke P1's scripted pick, so the joiner script goes to the top-right corner.
- 2026-11-14 day: default on for vanilla + P+ too. net_test (CSS=1 now the default, scripts net_[pplus_]{host,join}_css)
  at PM_NET_LAG=60: vanilla 45/45, P+ 56/56, REX 49/49 in sync, 0 DIVERGED. Two matches (MULTI=1, scripts *_css_multi:
  host quits match 1 from pause, results, CSS #2 re-links with tags 3/4, START only): P+ 217/217, REX 233/233; the old
  REX late-match DESYNC did not show up (match 2 ran ~26k frames).
- Test: `BUILD=build_rex sh tools/net_test.sh 170 PM_NET_LAG=60` (CSS=1 is the REX default; scripts
  tools/regress/net_rex_{host,join}_css.script; net_test uses a fresh NAND per instance and autopress only for
  vanilla). First run: both CSS + stage select in lockstep, identical records, match 49/49 checkpoints in sync.

## Rooms (2026-11-14, step 1 of Dolphin-style netplay)
- User plan: public or private rooms, room codes, Steam invites, room screen; then everyone boots together synced
  from frame 0 (step 2); then up to 4 players (step 3).
- pm_net (netrelay/relay.cpp, protocol in its comment block): every lobby is k_ELobbyTypePublic because Steam never
  lists private lobbies (a code could not find one). Lobby data `vis` = pub|priv; the room list filters `vis=pub`;
  private rooms get `code` (6 chars, no 0/O/1/I/L) and are found by `CODE <tag> <code>` (filters pm + code).
- Slots are host-owned: lobby data `p2` = first member with role play; more "play" members watch until P2 frees up.
  START sends GO to p2 only (others spectate, as before). P3/P4 show as "coming later".
- Kick: lobby data `kick` = member id, that member leaves itself (Steam has no kick); the host re-kicks it if it
  comes back. Joins check lobby data `pm` against our tag (invites skip the list filter): mismatch -> leave + ERROR.
- Invites: our own online-friends list (FRIENDS / INVITE_TO -> InviteUserToLobby); pm_net has no window, so the
  Steam overlay invite dialog cannot show. Under app 480 a friend only receives the invite while their Project Nexus
  Online panel is connected (GameLobbyJoinRequested_t reaches pm_net). Clicking Join from Steam with Project Nexus
  closed would start app 480 (Spacewar), not us: a real fix needs our own Steam App ID.
- UI: net/room_ui.h DrawRooms, shared by the launcher Online panel and the in-game overlay; state in LobbyClient
  (ROOM/MEMBER/ROOM_END, FRIEND/FRIENDS_END, CODE_NOT_FOUND, KICKED).
- Tested: client protocol harness (scratch room_test.cpp), net_test + RELAY=1 in sync. NOT tested: anything on
  real Steam (Steam client not running on the dev PC; join/invite/kick need a 2nd account or PC).

### Step 2: boot sync (2026-11-14)
- PM_NET players (started by a room) meet in session::PreBoot before the first guest instruction; the host sends
  autosv0/1.bin, each joiner boots from a copy of its NAND with them (logs/nand_online_p<port>). PM_NET_BOOTSYNC=0 off.
- Every scene except scMemoryChange/scMelee runs in menu lockstep (MenuScene/MenuPads, tags count scenes). Frame-locked
  time + AX only inside lockstep scenes; the decrementer fires by frame time while frames run (wall clock after
  100 ms without a frame: REX scStrap sleeps without frames). A scene that goes apart is played free until the next one.
- Fixes found: menu pump stash (picks arriving early), WaitType keeps inputs while a joiner waits for its start state.

### Step 3: up to 4 players (2026-11-15)
- Star: every joiner links to the host (transport: N peers, Message.from, SendTo). MSG_HELLO = port + player count.
  Inputs (MSG_INPUT, MSG_MENU_INPUT, MSG_MENU_LEAVE) carry their port; the host relays each joiner's to the others.
- Per-port remote inputs, prediction and rollback; checkpoints: the host compares every joiner, a joiner the host.
  Start state per joiner (its own page diff). Spectator log = 4 pads per frame. Ports < players forced human.
- pm_net: lobby data p2/p3/p4 (play members in arrival order), START sets "player" = comma list and GO host <peer> <n>;
  the host relay opens one game connection per extra player (Steam channel 0; tests: --player-listen <port>).
- Test: PLAYERS=3|4 sh tools/net_test.sh (extra joiners null backend, connect after the main joiner).
- Open: intermittent late-joiner DESYNC where only sound buffers differ (see STATE.md).

## Direct play (2026-12-15): the second way to connect, no Steam (netrelay/direct.inl)
- User ask: netplay as a second option in all 3 games, like Project Gauntlet's (join codes, direct address, no
  server of ours). The game is unchanged: as with Steam it talks TCP to pm_net on 127.0.0.1:28100
  (PM_NET=host|join), so vanilla, Project+ and REX all get it, with the same boot sync, shared menus and rollback.
- pm_net `--direct-control <port>` (launcher and in-game overlay; text protocol in direct.inl's header, a superset
  of the room lines of `--control`), or `--direct-host <n>` / `--direct-join <target>` for tests.
- Link per joiner (star, like players 3-4 over Steam): UDP, packets `'N' 'X' type conn(4)`: SYN/SYNACK, DATA
  (seq + up to 1100 bytes), ACK (next expected + 64-bit map of segments held after a gap), PUNCH, BYE. The stream
  is in order and without loss: resend on the ack map (after 1.25 round trips) or on a timeout (2 x round trip +
  10 ms, 30..1000 ms, x1.5 per timeout; first resend already when 3 later segments arrived), window 64..2048 segments (grows per ack, halves on a loss, once per round
  trip). Small segments (pad inputs) are repeated with the next ones, so a lost input costs one frame, not a
  timeout. Frames in the stream: `{channel, length16, bytes}`; channel 0 = game bytes, 1 = our text lines (HELLO
  <tag>, WELCOME, ROOM <count> <slot>, START <players>, KICK, REFUSE <text>).
- Host: UDP port 28120 (or any free one), UPnP AddPortMapping (1 h lease, then permanent; removed on exit), STUN
  from the play socket (Google + Cloudflare: two different answers = symmetric NAT). Join code = public IPv4 +
  port, 10 Crockford base-32 characters (XXXXX-XXXXX), the same format as Project Gauntlet. "Let in": the host
  sends PUNCH packets to a joiner's own code for 2 minutes (hole punching from both sides).
- Room: joiners are P2-P4 in join order; the build tag (LobbyClient::MakeTag) must match or the joiner is refused
  with both tags in the message. START: the host relay opens one connection per joiner to the game's port, each
  joiner relay listens on 28100 before it says GO. A link without packets for 15 s is closed. The relay exits
  with the game.
- Privacy: no address and no code goes to logs/pm_net.log (lines are logged by their first word).
- UI: net/room_ui.h DrawDirect (launcher Online panel and in-game overlay, which now both ask "Steam rooms" or
  "Direct play" first; the overlay no longer starts Steam by itself). No spectators in direct play yet.
- Tests: scratch harness (fake games, 10 MB each way + 200 small round trips, PM_DIRECT_LAG / PM_DIRECT_LOSS,
  4 players, wrong tag); `DIRECT=1 sh tools/net_test.sh` runs real games through it. NOT tested: two homes over
  the internet, UPnP on a real router (this house's router has none), Linux build, the UI by hand.
