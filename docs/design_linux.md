# Linux port (started 2026-11-15)

Target: Ubuntu 24.04 x86_64 (WSL2 on the dev PC for build + headless tests; a real Linux PC or Steam Deck for the
final check). Android/ARM64 later: keep host code free of x86-only paths (generated code already uses simde).

## Platform layer
- Fibers: `runtime/src/fiber.h`, POSIX backend = ucontext (mmap stack + guard page). swapcontext does a
  sigprocmask syscall per switch; if guest thread switches show up in profiles, replace with a small asm switch.
  Android bionic has no makecontext: it needs that asm switch anyway.
- Guest memory: `runtime/src/memory_posix.cpp` = 4 GB PROT_NONE reservation, MEM1/MEM2 memfd mapped twice
  (cached + uncached mirror), other regions anonymous. Assumes 4 KB host pages (WGPIPE page protect, PM_WATCH_PAGE);
  16 KB-page ARM hosts need a look.
- Diagnostics: `runtime/src/host_diag.h`; Windows `host_diag_win.cpp` (moved out of main.cpp unchanged), POSIX
  `host_diag_posix.cpp`: SIGSEGV/BUS/ILL/FPE/TRAP on an alt stack -> guest address + backtrace (dladdr names,
  -rdynamic), exit 3; PM_WATCHDOG samples the main thread with SIGUSR2, exit 4; abort -> 5. PM_WATCH_ADDR
  (debug registers) Windows only.
- Small fixes: hle/sd.cpp fopen, net/session.cpp setenv.

## Build
- `sh tools/build_linux.sh deps` once (apt packages), then `sh tools/build_linux.sh [vanilla|pplus|rex]`.
- Aurora: external/aurora/build_linux (Dawn prebuilt package, SDL3 built from source). Runtime:
  runtime/build_linux[_pplus|_rex]; generated*/ shared with Windows. Static libs linked in one --start-group.

## Not ported yet
- Add to Steam (Linux shortcuts.vdf path differs).
- In-game Online overlay (net/online_overlay.cpp) still Windows only; the launcher's Online panel works on Linux.
- Online over Steam on Linux: built (pm_net + libsteam_api.so, lobby_client fork/exec) but NOT tested with a
  running Steam client yet (WSL has none). Needs a real Linux PC / Steam Deck.
- XInput fallback (SDL3 pads cover Linux). AppImage (tarball for now; AppImage needs FUSE, awkward under WSL).

## Player setup flow (2026-11-15)
- Release = `dist/ProjectNexus-Linux-<ver>.tar.gz` (`python -I tools/package.py --linux`, works from Windows):
  tracked files + decomp config + Aurora build_linux static libs/headers + prebuilt `runtime/build_linux/launcher`
  and `recomp/build_linux/XenonRecomp/XenonRecomp` (+ PREBUILT marker) + `ProjectNexus.sh`. ~62 MB. Same
  FORBIDDEN safety net as Windows (+ `projectm`). All binaries static except libc/libstdc++/libz.
- Player needs distro packages only: `clang g++ cmake ninja-build python3 wit 7zip 7zip-rar` (nexus_build.py APT_PACKAGES,
  printed on failure; set up never runs sudo). No bundled wit/7-Zip/Python on Linux.
- tools/nexus_build.py: Linux branch (build_linux* dirs, recomp/build_linux, system wit/7z, clang).
- Verified: Linux XenonRecomp output = Windows output (365/366 identical, ppc_context.h CRLF only); Ubuntu wit
  3.01a extract = Windows wit 3.05a extract (main.dol, boot.bin, 5314 files).
- Player-style test 2026-11-15: tarball unpacked in ~/nexus-e2e, set up from the .wbfs and the two .rar downloads:
  vanilla 3 min, P+ 3 min, REX 5 min (32 cores, 7 jobs). Headless regress there: vanilla_match, pplus_vs, rex_vs,
  rex_classic all ok.
- Portability bug fixed: prelink/relfuncs sorted Paths (case-insensitive on Windows only) -> REX pf/plugins
  Physics/lavaInjectLoader swapped homes on Linux, the Syringe record check said STALE. Now sorted by
  name.lower() on every OS; Linux rex.layout.json = Windows one (0 differing modules).
- Launcher on Linux: fork/exec (log redirect, cwd, nice 10 for set up), waitpid polling, Noto/DejaVu fonts,
  graphics API list auto/vulkan, Collect logs = tar.gz on ~/Desktop, updater checks via curl and opens the
  release page (asset prefix ProjectNexus-Linux, .tar.gz).

## Status (2026-11-15, WSL2 Ubuntu 24.04, clang 18, cmake 3.28)
- Aurora + runtime build clean (only link fix: system zlib). test_broadway passes.
- Headless (PM_NO_GPU) vanilla boot -> scSelctCharacter with PM_AUTOPRESS; watchdog exit 4 OK.
- WSLg window renders title/menus/CSS (~45 fps incl. boot; Dawn skips llvmpipe, picks the WSLg GPU adapter).
- WSL: default user `dev` (passwordless sudo; `-u root` still works). Builds on /mnt/g are slow (9p); the
  player-style test unpacks the tarball into ~/nexus-e2e (ext4).
