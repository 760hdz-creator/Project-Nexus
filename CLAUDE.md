# Project M — Super Smash Bros. Brawl (Wii) Static Recomp + Project+

Target: **Super Smash Bros. Brawl** (Wii, USA, `RSBE01`, Rev 2) with **Project+** built in natively.
Goal: native Windows x64 port by static recompilation. Linux/mobile later (keep generated C++ free of x86 intrinsics).
Method: own Broadway recompiler (`recomp/`, forked from the user's patched XenonRecomp, MIT notice kept) + own HLE runtime. Never a byte-matching decomp.

## 1. Rules (Caveman + Ponytail)
- Terse output. Smallest change that works. `STATE.md` (max 50 lines) is the source of truth; read it first, update after each milestone. Long findings go in `docs/`.
- Everything stays inside `G:\Project M`. `G:\Project Zero`, `C:\SCDA-Recomp` are read-only reference.
- Never commit game data (`*.wbfs`, `Disc/`, `*.dol`, `*.rel`, `*.gct`, Project+ files) or `.env`/keys. No push/remote without the user asking (GitHub suspended).
- Path has a space: quote every path in scripts.
- Autonomous, no check-ins; give ETAs in status updates.

## 2. Inputs
- `Super Smash Bros. Brawl (USA, Canada) (Rev 2)/*.wbfs` -> `Disc/DATA` via `external/wit/.../wit.exe extract --psel DATA`.
- Hashes match `external/brawl-decomp/config/RSBE01_02/build.sha1` (main.dol + 126 RELs).
- Symbols/function sizes: `external/brawl-decomp/config/RSBE01_02/symbols.txt` and `rels/<name>/symbols.txt` (doldecomp/brawl, dtk format). Use as function bounds.

## 3. References (read only, never copy code)
- BrawlRecompiled / WiiCompiled (GPLv3): how WGPIPE stores and display lists reach the GX layer.
- Dolphin `Interpreter_Paired.cpp`, `Interpreter_FloatingPoint.cpp`, `Interpreter_LoadStorePaired.cpp`: ps0/ps1 and GQR semantics.
- Aurora (MIT, Luke Street): GX on WebGPU, planned graphics dependency.

## 4. Broadway vs Xenon (recompiler traps)
- Primary opcode 4 = paired singles (not VMX). Opcodes 56/57/60/61 = psq_l/psq_lu/psq_st/psq_stu.
- Each FPR = ps0 + ps1. Single loads/ops write both; double ops write ps0 only (verify vs Dolphin).
- psq_l/st: GQR contents are runtime values; emit a runtime switch on type/scale; W=1 -> ps1 = 1.0.
- 32-bit CPU: CA/CR0 computed on 32 bits.
- WGPIPE `0xCC008000` stores are a FIFO, not memory.
- Memory: MEM1 0x80000000 (+ uncached mirror 0xC0000000), MEM2 0x90000000 (+0xD0000000).

## 5. Layout
`recomp/` (our recompiler), `config/`, `tools/`, `runtime/`, `docs/`, `external/` (ignored: decomp, wit), `generated/` (ignored), `Disc/` (ignored).
