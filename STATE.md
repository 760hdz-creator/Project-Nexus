# STATE — Project M: Brawl (Wii RSBE01 Rev 2) static recomp + Project+
## Inputs (verified 2026-11-09)
- WBFS -> `Disc/DATA` (wit 3.05a, DATA partition). main.dol sha1 a09cb9af... = decomp RSBE01_02; 126/126 RELs match build.sha1.
- Decomp symbols: `external/brawl-decomp/config/RSBE01_02/` (34889 DOL symbols with sizes + per-REL symbols/splits).
## Done
- 2026-11-09: repo init (local git, no remote), .gitignore (game data), CLAUDE.md, recompiler fork `recomp/` (XenonRecomp ddd128b + Project Zero patches, thirdparty libs ignored; see recomp/THIRDPARTY.txt).
## Next (ranked)
1. Recompiler: DOL + REL loader, function list from decomp symbols (replaces XenonAnalyse). ETA 2-3 days.
2. Broadway ops: replace opcode-4 decode with paired singles, psq_l/st (56/57/60/61) with runtime GQR, ps0/ps1 FPR model, 32-bit CA/CR0. Unit tests vs Dolphin semantics. ETA 3-4 days.
3. Clean full translation of main.dol + 126 RELs (pre-linked at fixed addresses). ETA 2 days.
4. Spike: WGPIPE/display-list -> Aurora bridge design. ETA 1-2 days.
5. Runtime HLE (OS, DVD, VI, AX, WPAD, IPC/IOS) + memory map -> title screen. ETA 2-3 weeks.
6. Project+ native integration (GCT pre-patch, C2 inserts as functions, pf/ redirect). Confirm P+ Brawl revision first.
