# STATE — Project M: Brawl (Wii RSBE01 Rev 2) static recomp + Project+
## Inputs (verified 2026-11-09)
- WBFS -> `Disc/DATA` (wit 3.05a, DATA partition). main.dol sha1 a09cb9af... = decomp RSBE01_02; 126/126 RELs match build.sha1.
- Decomp symbols: `external/brawl-decomp/config/RSBE01_02/` (34889 DOL symbols with sizes + per-REL symbols/splits).
- Read-only refs (never copy code): `external/ref-brawlrecompiled` (GPLv3).
## Done
- 2026-11-09: repo init (local git, no remote), .gitignore (game data), CLAUDE.md, recompiler fork `recomp/` (XenonRecomp ddd128b + Project Zero patches, thirdparty libs tracked; upstream list recomp/THIRDPARTY.txt).
- 2026-11-09: `tools/prelink.py` -> assets/brawl.elf + .functions.toml (92590 funcs incl. 68 MWCC _save/_rest gpr/fpr entries), .layout.json, .branches.bin (68993 far REL24), .jumptargets.bin (1184 tables, 15714 targets). Homes 0x82000000-0x82F23000; relocs only types 1/4/6/10.
- 2026-11-09: Broadway backend `recomp/XenonRecomp/broadway.inl` (ps ops, psq_l/st(x/u) via `ppc_psq_load/store` + ctx.gqr[8], ctx.ps1[32], single ops fill ps1, GQR mtspr/mfspr, other SPRs ignored) + crclr/crset/fcmpo/lmw/stmw/rlwnm/mfxer/mfctr/rfi/sc. bctr in a function with jump targets -> `switch(ctr)` to labels, default indirect call. Function table at guest 0xA0000000 (PPC_FUNC_TABLE_BASE).
- Build: `tools/build_recomp.bat`; run `recomp/build/XenonRecomp/XenonRecomp.exe config/brawl_config.toml recomp/XenonUtils/ppc_context.h` (4 s). `tools/build_runtime.bat` builds `brawl_ppc.lib` (all 366 files compile, ~10 min) + `test_broadway` (11/11 pass).
- ACCEPTANCE CLEAN: `python -I tools/check_recomp_acceptance.py docs/recomp_brawl.log` all 0 (92632 funcs; allowlist sub_800053C0 boot code). @N switch tables found by code pattern in prelink (1191 tables, 15759 targets).
- Runtime design decided: `docs/design_runtime.md` (memory map, loader, fibers scheduler, HLE by name, GX->Aurora with WGPIPE store detection in recompiler).
- 2026-11-09 RUNTIME BOOTS (runtime/: main.cpp memory.cpp loader.cpp timebase.cpp guest_call.cpp hle/*.cpp): guest map ok, OS banner + NW4R EF + VI banners print, reaches main -> gfApplication::init -> NANDInit -> ISFS_OpenLib -> IOS_Open -> OSSleepThread (hangs: no IPC reply, no scheduler).
  - HLE by name: `HLE(name)` from runtime/src/brawl_symbols.h (tools/gen_hle_symbols.py). os_init.cpp (HW init no-ops, OSExceptionInit sets OSExceptionTable 0x805A0640=0x80003000), os_cache.cpp, os_report.cpp (guest printf), vi.cpp (60 Hz retrace + callbacks via GuestCall on irq stack 0x82FFFF00), gx_fifo.cpp (WGPIPE sink).
  - HW reg pages 0xCC000000/0xCD000000/0xCD800000 mapped as dummy RAM (reads 0). Real __OSInterruptInit + IPCCltInit run on it.
  - Recompiler: sc = no-op; WGPIPE stores (base reg from lis 0xCC01) -> PPC_MM_STORE_* -> PpcWgpipeWrite8/16/32 (2466 sites). mftb TBU/TBL 32-bit.
  - Run: `PM_WATCHDOG=<s>` samples host stack. Exit 3 = crash (prints guest addr + generated line), 4 = watchdog.
  - Fix in ppc_context.h pending: storeFromGuest uses stale csr; runtime seeds ctx.fpscr.csr = getcsr() per context (zero csr unmasks host FP exceptions -> 0xC000008F).
- 2026-11-09 GAME LOOP RUNS (no graphics/audio/input yet): fiber scheduler (`runtime/src/scheduler.cpp`: SelectThread port over guest RunQueue, fiber per OSThread, idle Pump: VI retrace 59.94 Hz, decrementer alarms via PPCMtdec, deferred IOS/DVD callbacks), IOS HLE (`hle/ios.cpp`: /dev/fs+NAND files -> <root>/nand, /dev/es, /dev/stm with pending eventhook), DVD HLE (`hle/dvd.cpp`: DVDReadAbsAsyncPrio from Disc/DATA/files via FST, word offsets), WPAD/KPAD no-controller stubs, AI/DSP stubs. 8 guest threads; main loop waits on retrace queue.
  - Diagnostics env: PM_WATCHDOG=<s> (host stacks + guest thread dump with sleptFrom), PM_SCHED_LOG, PM_IOS_LOG, PM_DVD_LOG. `HLE_ORIG(name)` + `HLE_DECLARE_ORIG(name)` call the original body.
  - TEMP: GXDrawDone/GXPixModeSync return immediately (hle/gx_fifo.cpp) until the GX bridge exists.
- 2026-11-09 REACHES scBoot (start -> scStrap -> scMemoryChange -> scBoot; Boot.pac/info.pac loaded, no save data). OSLink HLE at homes (`hle/os_module.cpp`, assets/brawl.layout.bin from prelink, pristine section reset). IOS36 memory map (MEM2 arena hi 0x935E0000, IPC 0x935E0000-0x93600000; Project+ relies on it). MEM1 arena end 0x80003110 = FST addr. SC getters (English/16:9). IOS_Read/Write = unnamed fn_80212730/fn_80212938. File cache writes to nand/tmp. psq scale tables (was ldexpf per op). PM_ARENA_LOG traces arenas.
## Notes for runtime
- GQRs are per-thread ctx: new thread ctx must zero gqr[] and set GQR2-5 like OSInitFastCast (GQR0 must be 0 or psq_st prologues corrupt).
- Locked cache: mtspr 922/923 (DMA_U/L) ignored, dcbz_l targets 0xE0000000. Check LCLoadBlocks/LCStoreBlocks callers; may need memcpy on DMA_L + 0xE0000000 mapped.
- ps ops skip HW 25-bit rounding of frC (possible tiny float diffs).
## Next (ranked)
1. GX bridge (BLOCKED: Aurora build downloads prebuilt Dawn/SDL3; auto-mode classifier denied running tools/build_aurora_test.bat -> needs user OK). Design decided: guest GX SDK runs unmodified. WGPIPE sink emulates the CPU FIFO (write bytes at the GXFifoObj write ptr in guest RAM, update PI_FIFO_WPTR 0xCC003014 so GXEndDisplayList works; track GXSetCPUFifo/GXSetGPFifo). When CPU==GP FIFO, feed bytes to upstream Aurora `aurora::gx::fifo::process(data,n,bigEndian=true)` (external/aurora, encounter/aurora f77492f). Patch Aurora: CP array base 0xA0-0xAF (phys -> guest ptr), BP tex image3 (phys>>5 -> guest ptr + decode/cache), EFB copy to XFB/texture. PE finish (BP 0x45) / token (BP 0x47/0x48) -> deferred call of guest interrupt handler (table 0x80003040). GXCallDisplayList HLE -> process guest DL bytes. Window + present on XFB copy / VI. Ref: external/ref-brawlrecompiled gx_fifo.cpp (read only).
2. Audio: DSP-level AX HLE (mix voice PBs per AX frame, SDL3 out, fire __AXOutAiCallback/__AXDSPDoneCallback).
3. Input: SDL3 -> PAD (GC) + WPAD/KPAD (remote/classic).
4. Project+ native integration (GCT pre-patch, C2 inserts as functions, pf/ SD redirect via /dev/sdio). Confirm P+ Brawl revision first.
