# 2026-12-28: RecompLauncher reports + netplay on two PCs (released as v0.1.25, replies posted)
- NETPLAY DESYNC, ROOT CAUSE: the stage. Each side makes its own random stage pick; MatchSetup copied the host's stage
  only as scMelee starts. For stage kinds 19 (Lylat Cruise) and 25 (Castle Siege) scMemoryChange has already created a
  stage-change task (sora_melee 828CB190, checks melee +0x1A for 19/25). Joiner's own pick 19/25 + another host stage:
  the task waits for ever, no fighter is created, DESYNC from frame 120. FIX: session::StagePicked (MSG_STAGE) as
  scSelStage closes. A/B on one PC, joiner forced to 19: old 4/4 DESYNC, new 0/4. Two PCs: 4 matches, 0 DESYNC.
  Test env: PM_PICK_STAGE=<n>, PM_NET_OLD_STAGE=1 (without the fix). Custom stages (53) -> Final Destination online.
- CHOPPY SOUND ONLINE: the sound reserve only shrank (10-25 ms left of 40-100), online sound comes in 17 ms batches.
  audio_out_sdl.cpp SteerReserve plays up to 1% slower/faster to hold the target; one gap refills half of it; 10 calm
  seconds give 20 ms back. Two PCs, during the match: old 43 gaps and lowest 0-1 ms, new 4 gaps and lowest 53-87 ms.
  PM_AUDIO_NO_RATE=1 = off. Not judged by ear yet.
- NETPLAY OVER THE INTERNET: home routers drop packets from unknown addresses. Meeting point: tools/meet_server.py,
  client in netrelay/direct.inl, tools/nat_test.sh (6/6). Deployed, see below.
- Reports: shader builds on 2-8 threads (Aurora patch), files read ahead in the background (file_warm), a quick tap is
  no longer lost, libusb only with a Nintendo adapter plugged in, more log lines. 214855 (no music): see below. No cause found: 219694 (sound
  errors; its log shows none), GitHub #3 (crash at start; libusb is a guess).
- Natural stage picks (no PM_FORCE_STAGE): 8 REX + 4 P+ pairs, 0 DESYNC, same stage file on both sides. The old REX "1 in 8"
  desync: 22 more pairs with the fix on 2026-12-28, 0 DESYNC (30 in all; at 1 in 8 that is a 2% chance). 4 old-code pairs: also 0. VS mode always runs scSelStage (sora_scene 82C6159C), so StagePicked always runs.
- 110 ms ping + 3% loss (PM_DIRECT_LAG=40 PM_DIRECT_LOSS=3): in sync; sound gaps in the whole run 9, old code 44-50.
- Meeting point DEPLOYED 2026-12-28: meet.8gramlabs.com UDP 28130, systemd nexus-meet on the VM ttt2-server.
- Internet test 2026-12-28, home internet to a phone hotspot, join code, UPnP off, natural stage: connected through the
  meeting point, 52 checks in sync, 0 DESYNC, ping 32-144 ms, 1 rollback. Host sound: 13 gaps in 145 s, 4 of them after
  the first minute. One phone carrier only; not compared with the meeting point off.
- Before a release: bump VERSION (MSG_STAGE is a protocol change; rooms match by version).
- WIDE SCREENS (gfx_wide = fit | wide | stretch, PM_GFX_WIDE for tests): "fit" (default) = 16:9 with side bars, through
  AuroraSetMaxAspect (our Aurora patch). "wide" = in scMelee only, up to 32:9: gx_bridge.cpp WideProjection narrows
  the x projection per draw (3D shows more, HUD keeps its shape). Not touched: viewports that do not span the screen,
  and flat quads that cover the screen (CoversScreen). Aurora drops partial projection writes: send all 7 words.
  Windows narrower than 16:9 are still stretched, as before.
- Checked: vanilla, P+, REX and SSE matches at 21:9, vanilla at 32:9, 2 online pairs with one side wide: 0 DESYNC.
- 214855 (no music): the log has effects but no music voices, also in matches. Music files missing = matches never
  start; volume 0 = the same pattern as the log. New log line "[audio] volume in the game: music/effects".
- Presented picture measured at 1720x720: fit = 1280x720 at x 220; wide = the same in menus, full window in scMelee.
  The volume line was only seen at 1.00/1.00 (default), not with a moved slider. Linux: all three build, not run.
- Gates: regress 13/13 (4 of them with gfx_wide=wide). pplus_vs used to miss its character pick on an idle PC (0.1.24 too, 3 of 3; passes when the PC is busy). CAUSE: a second real controller takes P2, so no CPU; regress.sh now hides controllers. The net_*_css scripts had presses
  timed from boot, which made pairs miss the pick; removed. Spectator, 3 players, 2 matches in a row: in sync.

# 2026-11-20: v0.1.17 controllers 2-4 (reddit report: GC adapter, P2-P4 could not bind)
- Aurora starts port preferences {auto, none, none, none}: only P1 got a controller, F1 window fell back to keyboard
  targets for P2-P4. hle/pad_aurora.cpp: ports saved "none" -> auto at PAD init; "[pad] ports:" log on change;
  PM_TEST_VIRTUAL_PADS=<n> attaches SDL virtual gamepads (verified: GC adapter pad P1 + 3 virtual P2-P4).
  Regress vanilla_match, pplus_vs, rex_vs ok; Linux projectm compiles (WSL). No real 4-pad adapter test.

# 2026-11-18: forge #9 (Bazzite) + #6 follow-up -> v0.1.13; replies in regress_out/issue_replies_2026-11-18.md
- #9: Bazzite = image-based (rpm-ostree): no apt, read-only /usr. find_toolchain_linux shows DISTROBOX_HINT when
  /run/ostree-booted exists (Distrobox ubuntu:24.04 + APT_PACKAGES + zenity; README section). Tested: package list
  in stock ubuntu:24.04 docker (7zip-rar resolves, Rar codec present), preflight passes in the box; fedora:45 with
  /run/ostree-booted prints the hint; Ubuntu-built projectm/launcher need only libc/libstdc++/libm/libgcc_s/libz
  (all on Fedora 45, glibc 2.44). NOT tested on real Bazzite or Distrobox on SteamOS.
- #6: wit has no SteamOS/Arch/Fedora package -> Linux tarball ships wit 3.05a static x86_64
  (external/wit/wit-v3.05a-r8638-x86_64, local, from wit.wiimm.de; package.py WIT_LINUX, mode 755); WIT prefers it.
  Preflight runs before the disc extract and lists every missing tool (clang/clang++/cmake/ninja/wit/7z for mods).
- #8 waits on reporter logs; #5 parked (Wii Remote).
- v0.1.14 (same day, #6 replies): SteamOS hint reinstalls glibc + linux-api-headers WITHOUT --needed (SteamOS
  lists them installed but strips /usr/include). cmake_build drops a CMakeCache.txt made in another folder (moved
  install: "CMakeCache.txt directory ... is different"; reproduced + fixed in WSL; build dir kept, launcher lives there).
- #8 Deck logs on 0.1.12 (brawl/pplus/rex): pipewire 44100 Hz 1024-frame, NO underrun lines -> cushion works.
  Reporter wrote "sounds is gone completely": asked whether crackle gone or no sound at all. Dropped frames are only
  logged with underruns, so a stalled device would look the same: if "no sound", log dropped frames too.
  pplus.log: "X connection to :1 broken" then SIGSEGV in vkQueueSubmit (display gone first, exit-time crash;
  reporter: switched to Game Mode mid-run).
- v0.1.15: #8 reporter confirmed NO GAME SOUND at all on 0.1.12+ (Deck). ROOT CAUSE: 0.1.12 top-up AX frames
  (extra RunFrame while device < 40 ms, back to back with the wall-clock one) -> guest sound engine outputs mostly
  silence. Repro in WSL: SDL_AUDIO_DRIVER=disk (drains in real time; WSLg sink does not) + PM_AUDIO_WAV +
  PM_AUTOPRESS=1 PM_WATCHDOG=40: 0.1.12 pacing rms 672 / 17% nonzero vs no cushion 3046 / 72%. Spaced top-up
  (>= 1 ms) still lost half on 2 cores (taskset -c 0,1). FIX: AX frames by wall clock only, 40 ms silence prefill kept
  (rms 2998 vs 3194 all cores, 2847 vs 2948 on 2 cores, 0 underruns). Always-on log every 10 s of audio:
  "[audio] at N s: U underruns, D frames dropped, sound in P% of frames" (a silent game is now visible in logs).
- v0.1.16: #8 "no sound" on 0.1.15 was the Deck's WirePlumber stream-restore muting media.role=game streams
  (sinkinputs: Mute: yes, sink-input-by-media-role:game); reporter unmuted. CRACKLE remained: PM_AUDIO_WAV clean,
  parec capture of the speaker monitor 6.6 gaps/s of 17-20 ms, up to 386 ms missing per second in match action.
  Old underrun count (queued == 0 at Submit) was blind. CAUSES: (1) RunDue ran ONE AX frame per call; a frame slower
  than a retrace only reaches RunDue once per frame end (PollStarved) -> AX frames lost (1 core WSL: 10 s audio in
  45 s wall). (2) jitter > the 40 ms reserve. FIX: RunDue runs all overdue AX frames (cap 34, resync 100 ms;
  PM_AX_CATCHUP=1 = old) + SDL get callback OnPull counts real underruns and fills them + 20 ms reserve each (cap
  +60 ms, so up to ~100 ms latency; PM_AUDIO_NO_REFILL=1 = off); Submit re-primes 40 ms after a pause. Log line adds
  wall s (from first Submit), reserve, queued.
  WSL A/B (disk driver, 1024-frame period; noisy, base1 gave 105 and 22 gaps in two runs):
  all cores 0 gap ms vs 1881 base (1 run each). 1 core x3: fix 0.20/0.36/0.39 gaps/s vs base 0.81/0.75/0.39
  (gap ms ~equal, 714 vs 740). 2 cores x3: both ~0. 2 cores + busy-loop hog: no gain (217 vs 209 gaps; stalls
  > 50 ms, production 30 s audio in 36-38 s wall either way). An earlier 1-core run had fix worse (781 vs 179 ms).
  Submitted rms equal in all (guest sound engine fine with overdue catch-up, unlike 0.1.12's ahead-of-clock frames).
  In the final runs WSL no longer fell behind real time, so the Deck's lost-frame case was NOT reproduced; the disk
  driver drains slightly slow (queue climbs to 200 ms, drops: WSL-only). Windows regress 12/12 (cases reached
  further: pplus_sse pad read 15513 vs 8678). Not tested on a real Deck: asked reporter for a new parec capture.

# 2026-11-17: forge issues #5-#8: fixes RELEASED in v0.1.12 (forge + GitLab); replies drafted in regress_out/issue_replies_2026-11-17.md, not posted
- #7 (and #2) MSAA: Dawn accepts sampleCount 1 or 4 only, on every GPU/backend (tested d3d12 + vulkan: 2/8 abort
  rc 5 "Multisample count (8) is not supported"). Settings/launcher/F10 offer Off/4x; gfx_settings.h maps old 2/8
  to 4x with a "[gfx] gfx_msaa=N is not supported" line. Windows regress with gfx_msaa=4: 11/12 (regress_out/
  issues_win); rex_classic crashed once (guest write 0xD0 in sub_801AAFF0 after "Open failed
  /menu/intro/enter/chr0089.brres": random Classic opponent without intro data, pre-existing REX data gap),
  3/3 ok on rerun. Linux GPU regress subset with msaa 4 (vanilla_match, pplus_training, rex_training): 3/3 ok (regress_out/issues_linux).
- #8 Steam Deck crackle: audio cushion (scheduler.cpp): 40 ms silence queued at device open + one extra AX frame
  per Pump while < 40 ms queued (no bursts; wall-clock frames always run, THP waits on AX). PM_AUDIO_NO_CUSHION=1
  = old behavior. Underruns logged always ("[audio] N underruns"). ROOT CAUSE UNCONFIRMED: Windows A/B (even
  one core) shows ~0 underruns either way; WSLg RDP sink does not drain (useless repro). Need reporter logs.
- #6 SteamOS: no system headers (linux/limits.h). Game binaries need only libc/libstdc++/libm/libgcc_s/libz, so
  SteamOS updates do not break a built game. nexus_build.py find_toolchain_linux: header probe + SteamOS pacman
  hint (glibc linux-api-headers gcc clang cmake ninja; wit on Arch is AUR, unverified).
- #5 D-pad movement: not done; belongs to sideways Wii Remote (docs/design_wpad.md).
- Replies: post only when the user approves; ask reporters to retest on 0.1.12.

# Resume here (2026-11-16 night, PAUSED): REX ONLINE MATCH DESYNC (user asked to fix it)
- Repro: `NET_DUMP=1 BUILD=build_rex sh tools/net_test.sh 110 PM_RB_HEAPS=1 PM_NET_CHECK_EVERY=10` in a loop
  (scratchpad scripts are gone after a reboot; the loop just reruns until "checkpoint differs"). Rate: ~1 in 10 at
  CHECK_EVERY=120, ~6 in 14 at CHECK_EVERY=10 (the extra hashing seems to change timing). Fighters are the same
  every run (P1 Ness slot 11, P2 Mythra slot 137, created at gameframe 2 / 92 on both sides).
- Evidence (regress_out/desync_rex10, desync_rex; dumps nd_*.N, .raw, .mem1/.mem2): frame 0 page hashes are
  identical; by frame 10 the JOINER alone has rewritten 25 pages the host never touched: CommonResource
  80F9F000-80FC2000 (pointer words: host 014Exxxx, joiner 8054xxxx, constant delta 0x7F0603E0, i.e. the field points
  at a different object; the bytes at both targets are equal on both sides), OverlayCommon 80AD7/80B88/80B89 (float
  param tables), OverlayFighter1 81061000/810A1000 (149 words), 80588000, 83EEA000. Host-changed pages
  (80B87, 80B8A, 805A9, 80621, 935F0) also end up different. So: a one-shot write on the joiner right after the
  start state, not drift.
- RULED OUT: queued I/O replies at session::Begin (tried draining sched::DeferIo/RunDeferred before the hashes:
  the drain never found anything pending and desyncs continued; reverted, not committed).
- Next ideas: (a) find the writer: PM_NET_CHECK_EVERY=1 to get the exact frame, then a guest write watch on
  80FAED00 (a "[watch]" HLE store hook or a rollback.cpp page-protect trick) on the joiner; (b) state that is not
  in the transferred set but drives these writes (host-side runtime state: gfx/GX bridge, Aurora readback into
  guest RAM, sound streams, locked cache, thread contexts outside the heaps, REX/BrawlEx/Syringe globals in DOL
  .bss 0x8054xxxx-0x805Axxxx); compare what ran on the joiner between the state apply and frame 1
  (PM_SUSPEND_LOG, [sched] logs). Check whether 0x80540EE0 (joiner's target) is an object in DOL .bss that
  only the joiner initialised (e.g. a BrawlEx per-fighter config cache keyed by load order).

# Earlier (2026-11-16 evening): LINUX PORT
- RELEASED v0.1.11 on forge + GitLab (Setup exe + ProjectNexus-Linux-0.1.11.tar.gz), README updated. The
  "RELEASE TRAP" note below is done. Open: REX match desync, real-Steam Linux test, AppImage (questionable:
  setup builds into the install dir, an AppImage is read-only).
- Windows regress 12/12 confirmed (4 REX cases rerun after the pause: regress_out/win_fix2).
- Linux launcher on screen (WSLg): all 3 games READY; `--play brawl` (ids: brawl | pplus | rex; an unknown id just
  opens the launcher) boots to the save prompt. The game's main thread is named "Main thread": find it with
  `pgrep -f build_linux/projectm`, not `pgrep -x projectm`.
- FIXED: launcher swallowed SDL_EVENT_QUIT while a game ran (SIGTERM/logout left it hanging); now it leaves once
  the game exits. Linux game stdout is line-buffered (launcher logs lagged 4 KB; a crash lost its tail).
- NEW: PM_DISPLAY=secondary|<n> centers the game window on that display (Windows + WSLg); regress.sh defaults to
  secondary. The user wants every test window on the second monitor.
- NEW: Linux lobby tag gets ":linux" (lobby_client.h MakeTag) -> Linux and Windows players do not meet until
  cross-OS rollback is proven deterministic (1 of 4 cross-OS PM_NET_LAG=40 runs desynced).
- FIXED: setup build logs were huge (REX 590 MB): 975k -Wdeprecated-volatile in generated code; brawl_ppc now
  builds with -Wno-deprecated-volatile (Linux vanilla rebuild: 0 warnings, 37 KB log).
- Linux GPU regress with visible windows: 12/12 first try (regress_out/linux_gpu2, PM_REGRESS_TIME_SCALE=2).
- Windows net_test (loopback, PM_DISPLAY=secondary): vanilla 33 in sync, P+ 24, REX 16 of 18 runs clean.
- FIXED: REX online joiner hung at scStrap (1 in ~9 runs): the Syringe/BrawlEx loader sleeps with the main thread
  suspended while guest time is frame time (online lockstep), so the sleep never came due; the host gave up after
  60 s ("no input from the other side"). session::MenuWatch (called by sched::Pump): a lockstep scene with no frame
  and no peer wait for 3 s sends MSG_MENU_LEAVE (the other side frees the scene: "went apart"), frees it here and
  goes back to wall time; both relink from the next screen. Seen once in 10 runs after the fix
  ("[net] scStrap: no frame for 3 s"), match in sync. STATE open item (3) "CSS script hang ~2/10" may be this.
- OPEN (pre-existing): REX loopback match desync ~2 of 17 runs: frame 0 in sync after the state transfer, then
  "checkpoint differs at frame 120" (same fighters every run: slot 11 vs 137). Logs regress_out/rexloop_5,
  fix_rex5. Next time: NET_DUMP=1 loop to catch raw dumps, compare pages (tools/net_rawdiff.py).
- DONE: in-game Online screen on Linux (online_overlay.cpp: no _WIN32 guards; exe via /proc/self/exe, pm_net from
  runtime/build_linux). WSL test (PM_ONLINE_OPEN=1 opens it at muMenuMain): pm_net starts, "Steam not available"
  (no Steam client in WSL), as expected.
- DONE: Add to Steam on Linux (launcher Settings): steam_shortcut.h finds native (~/.steam/steam,
  ~/.local/share/Steam) or Flatpak Steam, checks /proc/*/comm == "steam", runs `steam -shutdown` / `steam`
  (or `flatpak run com.valvesoftware.Steam`); the shortcut runs ProjectNexus.sh with runtime/res/icon.png.
  Tested against a fake HOME (scratchpad sc_test.cpp): entry written once, art copied, account 0 skipped.
  Not tried with a real Steam client yet (none in WSL).
- NEXT: release prep (VERSION bump, both artifacts, README glibc note). (5) Steam online + Add to Steam on a
  real Linux PC / Steam Deck. (6) AppImage.

# Earlier (2026-11-15 night): LINUX PORT, player flow done
- DONE: Linux setup flow (nexus_build.py Linux branch, distro wit/7zip), Linux launcher, pm_net + lobby client
  ported, package `python -I tools/package.py --linux` -> dist/ProjectNexus-Linux-<ver>.tar.gz (63 MB), README
  "Linux (preview)". Player-style test: tarball in ~/nexus-e2e -> SET UP vanilla in 3 min -> regress vanilla_match
  ok headless. Windows launcher/pm_net/projectm still build. Details: docs/design_linux.md "Player setup flow".
- WSL user is now `dev` (passwordless sudo); `-u root` still works.
- DONE too: P+ and REX set up from the tarball (.rar needs 7zip-rar), prelink case-insensitive order fix (REX
  STALE syringe on Linux). Test install with all 3 games: WSL ~/nexus-e2e/ProjectNexus (./ProjectNexus.sh).
- RELEASE TRAP: VERSION still says 0.1.10 but the tree is past it (scheduler + Linux). On "push": bump VERSION,
  rebuild BOTH artifacts (Setup exe + `package.py --linux`), attach ProjectNexus-Linux-<ver>.tar.gz to the GitLab and
  forge releases too (docs/design_installer.md). Linux binaries need glibc >= 2.38 (README says so).
- CROSS-OS NETPLAY RISK: Linux and Windows builds of one version share the lobby tag (game:v<ver>) but come from
  other compilers/libm; untested together. Run a TCP net_test WSL <-> Windows, or make the tag OS-specific
  (lobby_client.h MakeTag) before a Linux release.
- LINUX GPU "HANG" SOLVED 2026-11-15 late: not a hang. Pads read, retraces and alarms run at the CSS (PM_PERF
  "[perf] frame ends" line now also counts PollStarved skips). The pad alarm reads at 60 Hz wall clock while WSLg
  frames run slower, so the script's stick holds moved the CSS hand fewer frames: it picked Ike at CSS+556 and never
  reached scMelee. regress.sh now runs every case with PM_MENU_LOCK=1 (one pad read per game frame): vanilla_match
  reaches scMelee GPU and headless. Old analysis below kept for reference (the watchdog lr was just a sample).
- FIXED: P+ boot stall ~1 in 10 under PM_MENU_LOCK (the regress "miss (attempt 1) last: <empty>" lines). Frame-lock
  time only moves per main-loop frame; the Syringe plugin load sleeps in OSSleepTicks before frames run, so the
  alarm never came due (tb frozen). Scheduler RunDue: offline menu lock + no frame for 100 ms -> EndFrameMode (wall
  time; next frame resumes frame time). 20/20 boots clean. PM_SUSPEND_LOG=1 traces OSSuspend/ResumeThread.
  regress.sh keeps a missed attempt's log as <case>.log.<n>.
- PAUSED 2026-11-16 night. With both fixes: Linux GPU regress (PM_REGRESS_TIME_SCALE=2) 12/12 first try; Windows
  regress was 7/7 first try when paused (rest still running -> check regress_out/win_fix/*.log for scene lines).
  NEXT: confirm Windows 12/12, then the list below from (2) (Linux launcher on screen) on.
- (old) LINUX GPU HANG: with the real renderer (WSLg, no PM_NO_GPU) every case stops at scSelctCharacter
  (read 964): frames keep rendering ([gx] frame 3600) but the guest main thread waits in gfFileIOManager
  fn_80023ECC (watchdog lr=80023FE4, r3=CC010000) forever: a file load never completes. Headless the same
  package build passes all cases. vsync off (gfx_vsync=0) same. rex_classic passed on retry once. Suspect the
  async load path vs Present timing on Linux (PollStarved / scheduler, docs: sched::PollStarved). Repro:
  ~/nexus-e2e/ProjectNexus, `PM_REGRESS_LINUX=1 PM_REGRESS_OUT=regress_out/gpu sh tools/regress.sh vanilla_match`.
  Next: PM_PERF=1 (poll counts, "[pad] read N"), compare DVD/ARQ/DI completion logs GPU vs headless; try a native
  Linux PC to rule out WSLg.
- Cross-OS netplay (Linux host headless in WSL, Windows joiner): no lag 33/33; rollback+PM_NET_LAG=40 3 of 4 runs
  clean, 1 run 2 DESYNC (not caught with dumps; scratchpad scripts xos_host.sh/xos_join.sh, PM_NET_DUMP ready).
- NEXT: (1) the GPU hang above. (2) look at the Linux launcher on screen (WSLg; zenity installed) and click SET UP /
  PLAY once. (3) Full Linux GPU regress with the window visible (old item 2).
  (4) Windows net_test for the scheduler change (old item 1). (5) Steam online on a real Linux PC / Steam Deck.
  (6) In-game Online overlay on Linux, Add to Steam on Linux, AppImage. Nothing pushed/released: user says "push".

# Earlier (2026-11-15 evening): LINUX PORT
- Linux layer committed (0311dbb..): ucontext fibers, memfd memory map, POSIX crash/watchdog (host_diag_*), Linux CMake,
  tools/build_linux.sh. WSL2 Ubuntu 24.04 installed; run as root: `wsl -d Ubuntu-24.04 -u root`. All 3 builds compile
  (runtime/build_linux[_pplus|_rex]); rebuild = `cmake --build runtime/<dir> --target projectm` inside WSL.
- Linux regress: `PM_REGRESS_LINUX=1 PM_REGRESS_OUT=regress_out/linux sh tools/regress.sh` (inside WSL, from /mnt/g/Project M;
  add PM_NO_GPU=1 for headless). Headless before the fixes: 10/12, all REX ok, P+ CSS misses = script flake.
- FIXED this session (committed with this note): frames slower than a retrace starved interrupts (no retrace/alarms/AX ->
  pads froze at CSS). sched::PollStarved at GXCopyDisp runs overdue interrupts + SelectThread(0). Normal speed: ~2 polls
  per run (loads). Test knobs: PM_FRAME_DELAY_MS=<n>, PM_POLL_STARVED=0 (A/B), PM_PERF prints poll count + "[pad] read N".
  vanilla_match script is scene-relative now (autopress runs until the first entry's scene); P+ CSS A taps held 4 reads.
  Windows regress 12/12 (3 first-attempt misses while other runs competed for CPU).
- NEXT (in order): 1) net_test (vanilla CSS, P+, REX) on Windows - scheduler change touches netplay paths (PollStarved is
  off while rollback/menulock run). 2) Full Linux GPU regress with the WSLg window visible (hidden window may block
  Present for seconds: PollStarved can't help there). 3) Linux launcher (WinHTTP updater, CreateProcess), pm_net/lobby
  client (CreateProcess), packaging (AppImage/tarball), Linux setup flow (tools/nexus_build.py). 4) STATE.md trim.
- PARKED: (a) MSAA 8x crash on GPUs without 8x (forge issue #2, workaround posted): probe sample count after device
  create, fall back 8->4->1, write back settings.ini. (b) REX SFX mute mid-match (user: Link vs Phantom Ganon, all SFX
  died ~3rd stock, music kept playing; no "[ax] voices full" line in their log). Asked user to rerun with
  PM_AX_DROPLOG=1 PM_MIX_LOG=1 (set in cmd, then launcher.exe). Slot 70 in REX is a multi-fighter slot: PM_FORCE_SLOT
  (now <player>=<slot>[:<costume>]) can't select Phantom Ganon; drive the real CSS instead.

# Resume here (2026-11-14 pm)
- 0.1.8 installed locally (not pushed). Rooms step 1 done (docs/design_online.md "Rooms"). Steam single-account
  test script: scratchpad room_steam_test.py (two pm_net --control on one account). Needs a 2nd account/PC: join,
  kick, invites. NEXT: step 2 (boot together, synced from frame 0), then step 3 (4 players).

# Earlier (2026-11-14 day)

## 0.1.6 built + installed (local only, not pushed)
- dist/ProjectNexus-Setup-0.1.6.exe installed to C:\Games\Project Nexus (silent update), 3 games rebuilt there
  (stamp 0.1.6), boot smoke ok. Not on forge/GitLab: user says "push" to publish.
- NEXT (user approved plan): Dolphin-style rooms. 1) room type public (listed, no code) / private (hidden, room code,
  Steam invites), room screen P1-P4 + spectators, host Start. 2) sync from boot (all games launch on Start).
  3) up to 4 players. Real test needs 2 PCs with Steam.

# Earlier (2026-11-14 night)

## Now: shared character select (REX online, user picked it 2026-11-14)
- DONE (docs/design_online.md "Shared character select"): menu lockstep on CSS + stage select (host P1, joiner P2,
  frame-locked pads), g_mtRand sync, MSG_MENU_*; REX default on (PM_NET_CSS=0|1). net_test REX (CSS=1 default):
  2/2 runs match 49/49 + 46/46 in sync, 0 DIVERGED. Old REX blocker solved: pad alarm sampling made scripts flaky.
- DONE 2026-11-14 day: shared CSS default in all builds; vanilla/P+/REX net_test in sync, MULTI=1 2-match P+/REX in sync
  (CSS #2 re-links), regress 12/12. Left: real pad test, REX DESYNC repro only if it shows again.
- Launcher controller support committed (701b851), untested with a pad.

# Older (paused 2026-11-13 evening)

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

## 2026-11-13 late session
- FIXED match-2 load crash: RestoreLocalSetup wrote the match records (Random already resolved) into gmSelCharData
  from CSS #2's first read. Now: MatchSetup snapshots gmSelCharData +0xB8 and no longer copies online records into
  it; restore runs on the scene report `-> scSelctCharacter` (session::OnScene from hle/pad.cpp PmPadScene), melee
  records <- pre-match copy, gmSelCharData <- its own snapshot. Two-root repro: match 2 loads and plays.
- FIXED 2026-11-13 (night): match 2 "DESYNC" from frame 0 with EQUAL memory: each side left a different OSAlarm
  (0x30) out of the checksum set (rollback.cpp g_alarms kept every alarm ever seen: menus run apart, mispredicted
  frames). Now a heap created over an alarm drops it and a rewind drops alarms first seen in undone frames.
  Two-root repro: match 2 in sync to the end (130 checkpoints).
- FIXED: online stutter + jumpy ping: every checkpoint frame (each 120) took 150-230 ms (byte-wise FNV + per-byte
  masking over ~72 MB, BuildSet 33M-step page scan). Now word-wise PageHash, granule masking, memchr page scan:
  longest frame <= 24 ms, ping samples 42-70 ms at PM_NET_LAG=20. New log line "[net] pacing: longest frame ...".
- Launcher footer shows the installed version (VERSION) - not looked at on screen yet.
- (old) match 2 DESYNCs from frame 0 (match 1 in sync; host "state to the joiner: 244 pages"). Next: repro with
  PM_NET_DUMP (NET_DUMP) on match 2, tools/net_rawdiff.py; suspect stale per-match state (rollback set/heaps,
  g_start, excluded ranges) or something the restore/OnScene now leaves different. Repro script:
  scratchpad multi.sh = host runtime/build_pplus/projectm.exe (dev root) + joiner copy in C:\Games root
  (projectm_nettest.exe), scripts tools/regress/net_pplus_{host,join}_multi.script, PM_NET_LAG=20, ~8 min.
- Auto-CPU tried and dropped: gmSelCharData P2 state 1 shows "CPU" on the card but the CSS makes no fighter token.
  Real fix = Dolphin-style netplay from the CSS (shared CSS, all players' inputs on ports 1-4), user asked for it
  with Steam 4-player + private/invite lobbies.
- Added: window starts centered (cfg windowPos was 0,0 = title bar off-screen); [pad] controller device list in
  logs; in-game Settings menu F10 / L3+R3 (settings_overlay.cpp: live volume, fullscreen, window resolution, VSync,
  MSAA, anisotropic, graphics API, Controls, Quit; pad-navigable) + same Graphics section in launcher Settings
  (gpu/gfx_settings.h keys in settings.ini; launcher SaveMixer keeps them); REX guard fn_8018F394 null ResFile
  (friend crash, Wario-Man on Wily Castle); Collect logs stages files and keeps only the last 2 MB of big logs
  (900 MB build logs made 7-Zip time out at 30 s -> truncated zips, game log missing).
- NOT YET: regress 12/12 on these builds; vanilla/REX builds of session.cpp changes untested online.

## (old) Open bug: online match 2 crashes while loading (both sides, same place)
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
