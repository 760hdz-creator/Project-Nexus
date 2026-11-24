# Split build: prebuilt runtime + game library

Players need no Visual Studio, Windows SDK, CMake, distro compiler or admin rights. Since 0.1.18.

## Two parts
- **`projectm` (exe)**: our runtime + Aurora, built by us and shipped, one per game (PM_PPLUS / PM_REX). ~7 MB, no game
  code (`tools/package.py` refuses a bigger one). Built with clang-cl (`tools/build_runtime*.bat`) or WSL
  (`tools/build_linux.sh`).
- **`game.dll` / `game.so`**: the recompiled code (`generated*/`) + `runtime/game/game_main.cpp`, compiled on the
  player's PC by `tools/game_lib.py`, next to projectm. Never shipped.

## Boundary (`runtime/src/game_abi.h`)
- One exported function, `PmGameInit(host) -> PmGameApi`. The exe passes 6 functions the recompiled code calls (WGPIPE
  writes, lr mismatch, toggle miss, timebase) and a hook lookup; it gets the function mapping, `__start`, the dirty-page
  map and the original bodies. ABI number, PPCContext size/offsets, code/image sizes and the hook list are checked at
  load; any difference = "press UPDATE GAME", no start.
- Hooks (`runtime/src/hooks.h`): `HLE(name)`, `HOOK(addr)` register by guest address; `HLE_ORIG(name)` / `ORIG(addr)`
  call the original body. `projectm --list-hooks` prints them -> `records/hooks_<game>.txt` (tracked: **refresh after
  adding or removing a hook**). game_lib.py turns the list into strong forwarders that beat the weak recompiled
  functions, so direct calls inside the library reach the runtime too.
- `g_ppcDirtyPages` lives in the game library (every guest store writes it); the runtime (PM_RUNTIME) uses a pointer.
- The exe and the library use different C++ ABIs on Windows (MSVC vs mingw). Only C-compatible structs and plain function
  pointers cross; no exceptions, no C++ objects.

## Compiler (`tools/game_lib.py`)
- llvm-mingw 20261104 (clang 23.1.5 + lld), SHA-256 pinned, downloaded once into `<root>/toolchain` (190 MB Windows zip,
  80 MB Linux tar.xz). `PM_TOOLCHAIN_DIR=<dir>` uses an unpacked one (dev box).
- Flags match the old CMake build: -O2, strict FP, no -march. Objects in `gameobj/` are keyed by content (source, headers,
  flags, compiler), so an update recompiles only what changed.
- Windows: `-gcodeview -gline-tables-only` + game.pdb: crash reports name the recompiled function and its line.
- Linux: the same clang targets x86_64 Linux with no system headers: `runtime/game/linux_prelude.h` (made by
  `tools/gen_linux_prelude.sh`, shipped in the tarball) is ppc_context.h's std + simde headers, expanded once. Links with
  -nostdlib; libc/libm symbols resolve from projectm at load.

## Dev loop
`tools\build_runtime.bat --target projectm` (runtime change) and/or `python -I tools/game_lib.py brawl|pplus|rex`
(generated code, ppc_context.h or hook change). `sh tools/regress.sh` tests exactly what players get.
