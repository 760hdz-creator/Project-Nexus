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
## Notes for runtime
- GQRs are per-thread ctx: new thread ctx must zero gqr[] and set GQR2-5 like OSInitFastCast (GQR0 must be 0 or psq_st prologues corrupt).
- Locked cache: mtspr 922/923 (DMA_U/L) ignored, dcbz_l targets 0xE0000000. Check LCLoadBlocks/LCStoreBlocks callers; may need memcpy on DMA_L + 0xE0000000 mapped.
- ps ops skip HW 25-bit rounding of frC (possible tiny float diffs).
## Next (ranked)
1. Runtime skeleton: memory map + loader + function table + run _xstart until first unimplemented HLE. ETA 1-2 days.
2. Recompiler: WGPIPE store detection (lis rX,0xCC01 base) -> PPC_WGPIPE_STORE_Un. ETA 0.5 day.
3. Runtime HLE (memory map MEM1/MEM2/mirrors/homes/table, OS, DVD, VI, AX, WPAD, IPC/IOS, OSLink to homes) -> title screen. ETA 2-3 weeks.
4. Project+ native integration (GCT pre-patch, C2 inserts as functions, pf/ redirect). Confirm P+ Brawl revision first.
