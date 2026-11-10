# STATE — Project M: Brawl (Wii RSBE01 Rev 2) static recomp + Project+
## Inputs (verified 2026-11-09)
- WBFS -> `Disc/DATA` (wit 3.05a, DATA partition). main.dol sha1 a09cb9af... = decomp RSBE01_02; 126/126 RELs match build.sha1.
- Decomp symbols: `external/brawl-decomp/config/RSBE01_02/` (34889 DOL symbols with sizes + per-REL symbols/splits).
## Done
- 2026-11-09: repo init (local git, no remote), .gitignore (game data), CLAUDE.md, recompiler fork `recomp/` (XenonRecomp ddd128b + Project Zero patches, thirdparty libs tracked; upstream list recomp/THIRDPARTY.txt).
- 2026-11-09: `tools/prelink.py` -> assets/brawl.elf (+ .functions.toml 92522 funcs, .layout.json, .branches.bin 68993 far REL24). Homes 0x82000000-0x82F23000; relocs only types 1/4/6/10.
- 2026-11-09: recompiler Broadway backend `recomp/XenonRecomp/broadway.inl` (ps ops, psq_l/st(x/u) via `ppc_psq_load/store` + ctx.gqr[8], ctx.ps1[32], single ops fill ps1, GQR mtspr/mfspr, other SPRs ignored) + crclr/crset/fcmpo/lmw/stmw/rlwnm/mfxer/mfctr/rfi/sc/etc. Build `tools/build_recomp.bat`; run `recomp/build/XenonRecomp/XenonRecomp.exe config/brawl_config.toml recomp/XenonUtils/ppc_context.h` (4 s).
- 2026-11-09 CLEAN TRANSLATION: only 14 "Unable to decode" (data words in .init 0x800044C0/0x800064xx). 366 files, 252 MB, 7788 ps ops.
## Next (ranked)
1. Unit-test Broadway ops vs Dolphin semantics (psq types/scales, merges, sum, madds, single->ps1 fill). Untested: ps ops round C operand to 25 bits on HW (skipped). ETA 0.5 day.
2. Spike: WGPIPE/display-list -> Aurora bridge design. ETA 1-2 days.
3. Runtime HLE (OS, DVD, VI, AX, WPAD, IPC/IOS) + memory map -> title screen. ETA 2-3 weeks.
4. Project+ native integration (GCT pre-patch, C2 inserts as functions, pf/ redirect). Confirm P+ Brawl revision first.
