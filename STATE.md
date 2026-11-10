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
## Notes for runtime
- GQRs are per-thread ctx: new thread ctx must zero gqr[] and set GQR2-5 like OSInitFastCast (GQR0 must be 0 or psq_st prologues corrupt).
- Locked cache: mtspr 922/923 (DMA_U/L) ignored, dcbz_l targets 0xE0000000. Check LCLoadBlocks/LCStoreBlocks callers; may need memcpy on DMA_L + 0xE0000000 mapped.
- ps ops skip HW 25-bit rounding of frC (possible tiny float diffs).
## Next (ranked)
1. Threads as fibers: HLE SelectThread (port decomp OSThread.c logic over guest RunQueue) + OSLoadContext switch = fiber switch; new thread fiber starts at OSContext srr0 with gpr1/gpr3, return -> OSExitThread. Idle loop runs interrupt sources (VI retrace time, alarms via __OSSetTimer/decrementer callback, IOS replies). VIWaitForRetrace should block only the caller.
2. IOS HLE at IOS_Open/Close/Read/Write/Seek/Ioctl/Ioctlv (+Async: reply via deferred callback queue): /dev/fs (ISFS -> host folder), /dev/es, /dev/stm/*, others -> ENOENT.
3. DVD HLE (DVDOpen/DVDFastOpen/DVDReadPrio/DVDReadAsyncPrio from Disc/DATA/files via FST), then GX -> Aurora, AX, WPAD/PAD.
4. Project+ native integration (GCT pre-patch, C2 inserts as functions, pf/ redirect). Confirm P+ Brawl revision first.
