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
- Launcher (WinHTTP updater, process start, Add to Steam), pm_net relay + lobby client (CreateProcess):
  online works only via PM_NET env (direct TCP) on Linux.
- XInput fallback (SDL3 pads cover Linux). Installer/packaging (AppImage or tarball).
## Status (2026-11-15, WSL2 Ubuntu 24.04, clang 18, cmake 3.28)
- Aurora + runtime build clean (only link fix: system zlib). test_broadway passes.
- Headless (PM_NO_GPU) vanilla boot -> scSelctCharacter with PM_AUTOPRESS; watchdog exit 4 OK.
- WSLg window renders title/menus/CSS (~45 fps incl. boot; Dawn skips llvmpipe, picks the WSLg GPU adapter).
- WSL: run as root (`wsl -d Ubuntu-24.04 -u root`), no Linux user created. Builds on /mnt/g are slow (9p).
