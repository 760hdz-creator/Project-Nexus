# Project+ v3.2.1 native integration: design

Input: `Project+.v3.2.1.Wii/Project+ v3.2.1 (Wii)/` (gitignored). `Project+/RSBE01.GCT`, `BOOST.GCT`, `pf/` (2 GB: 125 RELs, assets), `pf/plugins` (3 Syriinge RELs), `pf/injects` (DEFINE/MDEF .gct), `apps/project+/boot.dol` (launcher).

## Findings (2026-11-09)
- Revision: P+ targets our DOL (RSBE01 Rev 2). All 8 FighterXResource2 size words = 0x87C00; ~80% of DOL-text C2 blocks contain the replaced instruction verbatim (rest: relative `bl`s, deliberate replacements).
- GCT parse (scratchpad gct_inv.py; must handle po variants and `66200NNN` unconditional goto over embedded data): RSBE01 1807 codes, BOOST 1017 codes, both end exactly at F0.
  - C2 inserts: 755 + 471. 04 writes: 673 + 321. 06 strings: 141 + 119. C0 PULSE: 6 + 1. Gecko registers, ba/po, ifs, goto/gosub used.
  - Targets: DOL text 278 C2 + ~220 writes; DOL data/bss writes; MEM1 heap: 936 C2 + ~700 writes.
- Every heap C2 and nearly every heap write targets the 7 FIXED OverlayCommon modules (console load address in vanilla):
  sora_melee 27 @0x8070A940, sora_scene 1 @0x806BB480, sora_menu_sel_stage 11 @0x806B08C0, sora_menu_rule 18 @0x806A3A60,
  sora_menu_sel_char 10 @0x80682800, sora_menu_sel_char_access 17 @0x80680C40, sora_menu_name 16 @0x80673FA0.
  None are replaced by P+ RELs. Remaining heap writes: data at 0x80F9xxxx-0x80FCxxxx (CommonResource).
  No C2 into per-slot fighter/stage modules: P+ ships replacement RELs instead.
- `pf/module`: 125 RELs, 81 IDs. Many share an ID (10 stages on ID 45 st_final, 7 on 89 st_tbreak...). No symbols.
- Hooktype code swaps the codehandler hook (VBI <-> AXNextFrame) by self-modifying code: skip it, run the handler host-side.

## Plan
1. Prelink P+ RELs as variants: key by content hash (not module ID), own homes (extend home region past 0x82F23000).
   Function bounds without symbols: reuse vanilla bounds where bytes match, else discover (reloc targets, REL24 targets, ADDR32 into text, prologue/blr scan).
   OSLink HLE: pick the variant by hash of the loaded image.
2. Fixed modules (the 7 above): home = console section address, so P+ absolute addresses (Gecko targets and lis/ori constants in asm) work raw.
   Verify the P+ heap layout keeps them at the same addresses (heap-size codes change MEM2 sizes; log module loads in P+ mode).
3. Host Gecko engine (runtime): full codehandler semantics every retrace. Data writes go to memory; writes into recompiled code ranges, C0/C2/C6 are logged in discovery mode.
4. Recompile with P+ code patches: apply static code writes to images; splice C2 blocks inline at the site (they branch back mid-function); C0 blocks become functions the host engine calls; absolute ba/bla to 0x00xxxxxx alias 0x80xxxxxx (IBAT code).
5. File replacement: host-side `pf/` redirect in the DVD HLE (incl. files missing from the FST, correct lengths); disable P+'s own file-patch codes.
6. Later: pf/plugins (Syriinge), pf/injects, codes that are conditional on runtime state and touch code (function-table miss log -> add).

## Step 1 detail: function discovery for symbol-less RELs
- P+ RELs vs vanilla (same name): 61 modified (most 0.999 word-identical text + appended code; ft_link/koopa/zelda/robot/iceclimber/toonlink/pikmin shifted 0.25-0.5), 64 new. No symbols for any.
- Discovery (tools/relfuncs.py): entries = prolog/epilog/unresolved + REL24 reloc targets in own text + ADDR32 relocs into text that are not switch-table entries;
  switch tables found by the bctr pattern (lis/addi/lwzx/mtctr/bctr), length = run of entries inside the same function; end = next start (trim zero padding).
- Validate on the 126 vanilla RELs against decomp bounds before trusting it on P+ RELs.
- Result: vanilla validation 99.1% exact, 0 false starts, 17549/17549 jump targets (707 missing = unreferenced, merged into the neighbour). P+ RELs: 60869 functions, 10879 jump targets.
- P+ RELs import 27, 1, 16, 11, 18, 6 (vanilla only) and 40, 41, 3, 28 (each has exactly one same-name P+ replacement).
- P+ build = separate prelink run: `--overlay pf/module`. Same-name file replaces the vanilla module (imports to that ID resolve to it); other files are extra variants of an existing ID (nothing imports them). Output assets/pplus.*, generated_pplus/, runtime built with PM_PPLUS.
- layout.bin gains a per-module hash (FNV-1a of the first code section's file bytes, unrelocated); OSLink HLE hashes the loaded buffer to pick the variant.

## Codehandler facts (from Project+/Source, 2026-11-09)
- Codehandler entry 0x800018A8 (Syringe.asm). P+ runs it: after memory init (hook @80016C30), after REL loads (hook @800272B8: module patches must apply before module code runs), and every frame (Hooktype.asm: VBI during boot, AXNextFrame after strap; skip that code host-side).
- MultiGCT.asm: BOOST.GCT read to 0x80550010 (DOL bss area P+ claims; name ptr at 0x80550000) via game file IO (0x8001CBF4 SD read, disc fallback); chained after RSBE01.
- lavaInjectLoader (pf/plugins, Syriinge): runs each pf/injects/*.gct ONCE (data writes only; r15 hijack, return addr word at 0x800017F0, GCT ptr 0x800017F4).
- FilePatchCode.asm = P+ SD file replacement: superseded by the host pf redirect; disable it.
- Host engine plan: run RSBE01+BOOST at boot, after every OSLink, and once per retrace; injects once after their plugin would run (or at boot). Engine state (ba/po/gecko regs/if-stack) per run as the real handler.

## Bring-up log (moved from STATE.md 2026-11-10)
 - DONE: P+ image. `python -I tools/prelink.py Disc/DATA external/brawl-decomp/config/RSBE01_02 assets/pplus.elf --overlay "Project+.v3.2.1.Wii/Project+ v3.2.1 (Wii)/Project+/pf/module"`, recomp `config/pplus_config.toml` -> generated_pplus (acceptance all 0, 115383 funcs), `tools/build_runtime_pplus.bat` -> runtime/build_pplus/projectm.exe. tools/relfuncs.py = symbol-less function discovery (vanilla check 0 false starts). Recompiler: crmove, fall-through tail call.
 - DONE: OSLink picks variant by rel_hash; DVD HLE pf redirect (fake entries >= 0x100000, fake disc range at 8 GB; 3475 files).
 - DONE 2026-11-10: host Gecko engine `runtime/src/hle/gecko.cpp`. RSBE01.GCT in guest RAM at 0x83F00000 (walked there: 46/4E use code addresses), BOOST.GCT at 0x80550010 (HLE startSequence preloads + flag 0x8055000C). Engine = guest codehandler 0x800018A8 (function-table entry, gecko::Install); Hooktype: end of VISetNextFrameBuffer / __AXNextFrame HLE when the slot holds `b 0x800018A8` (VI slot preset at load). C0: MultiGCT/lavaInject emulated by byte match, hw-only blocks no-op, 3 logic C0s skipped (TODO recompile: .gecko is data now, beyond code range). 86/88 with Y&1 store to [grN] (P+ input tracker depends on it).
   Envs: PM_NO_GECKO, PM_GECKO_LOG (all code writes), PM_GECKO_SKIP=lo-hi (RSBE01 byte offsets not executed; bisect), PM_GECKO_RECORD=<path> (code patches seen).
 - DONE 2026-11-10 step 4 (static code patches): `assets/pplus.gecko_rec.txt` (recorded boot run) -> prelink `--gecko <rec> <P+ dir>`: single-valued code writes + C6 baked into image bytes (3215), C2 -> assets/pplus.splices.bin, recompiler inlines each block at its site (`EmitSplice`/`EmitSpliceRaw` in recompiler.cpp: block runs at its GCT RAM address, final word = goto site+4, bl into block = lr+goto, ba/bla alias 0x80xxxxxx, raw bc/CR/lswi/lswx/mtcrf/fctiw). C2 sites outside code = custom 1-word functions (12: 0x80003FF0, DOL data/bss slots). Code range starts 0x80001800 (`noload:.gecko_low` ELF section).
   `--fixed` homes the 7 OverlayCommon modules at console addresses (hdr + section offset, bss from OSLink r4; loader keeps "fixed:" sections as pristine only; OSLink aborts if loaded elsewhere).
   Prelink cmd: `python -I tools/prelink.py Disc/DATA external/brawl-decomp/config/RSBE01_02 assets/pplus.elf --overlay "Project+.v3.2.1.Wii/Project+ v3.2.1 (Wii)/Project+/pf/module" --fixed 27=8070A940:80B84DC0,1=806BB480:80708C40,11=806B08C0:806BB380,18=806A3A60:806B07E0,10=80682800:806A3960,17=80680C40:80682720,16=80673FA0:80680AA0 --gecko assets/pplus.gecko_rec.txt "Project+.v3.2.1.Wii/Project+ v3.2.1 (Wii)/Project+"`
 - 2026-11-10 P+ BOOTS TO CSS (scStrap -> scMemoryChange -> scBoot -> sqVsMelee -> scSelctCharacter, renders). Fixes on the way:
   * RSBE01.GCT at its console address 0x80566528 (GCTRealMate.ini -b; relative bl in blocks assume it), loaded at the first engine run (inside DOL .bss); HLE fn_803E9814 (VF/SD driver init) keeps the list across its memset of that area.
   * Engine = sub_800018A8 (strong PPC_FUNC over a 1-word image function) + table entry. BOOST.GCT loaded by the game's own MultiGCT C2 through `hle/sd.cpp` (gfFileIO::readSDFile served from the P+ SD folder; disc fallback jumps into readFile's epilogue, console-only-with-SD).
   * Syringe: sy_core.rel (P+ common2.pac entry 15, `tools/brawl_arc.py`) + pf/plugins RELs pre-linked via `--extra Project+.v3.2.1.Wii/extra_rels`. Plugins load from SD -> 0 loaded (TODO). Syringe runtime code patches (80026db4, 800272e0 -> sy_core) do not reach recompiled code (TODO if plugins needed).
   * DVD pf lookup falls back from `_en` names (common2_en.pac -> pf common2.pac). HW window 0xCC000000-0xCDFFFFFF mapped as dummy RAM (P+ hooks deref 0xCCCCCCCC = arena fill).
   * prelink --gecko also: splits at mid-function bctrl/bl/b targets (lis/ori/mtctr/bctr pattern; same-function bctr -> jump target label), functions for code inside blocks called by bl/bctrl, CODE@ (06) regions in bss with blr (44 snippets), embedded 46/66 snippets; P+ branches written into DOL text seed the same. Recompiler: blrl via switch over in-block bl return points.
   * One-liner: `sh tools/prelink_pplus.sh` (prelink + recompile) then `tools/build_runtime_pplus.bat` (~10 min).
   Debug envs: PM_MISSING_FUNC=1 (empty table slots report ctr/lr), PM_WATCH_PAGE=<hex>, PM_WATCH_GCT=1, PM_MEMSET_TRACE=<hex>.
 - 2026-11-10 P+ CSS RENDERS (full P+ roster, 4-stock). SD = FA layer HLE (`hle/sd.cpp`: FAFopen/close/stat/seek/read/write on the P+ SD folder; handles are guest structs, [[h+8]+0x264] = length for ReplacementSoundbankEngine). P+ FilePatchCode is spliced unconditionally (its 225664EC "sd mounted" guard is a Gecko if) and now serves pf/ from SD like console; DVD pf redirect stays as fallback.

## Mode scripts (headless, verified 2026-11-10)
Base: `scBoot@<100..1740 step 60>:A` taps, then `scSelctCharacter#1@300-400:B` (back to muMenuMain, Versus submenu, FIGHT preselected).
- Top menu: `muMenuMain#1@200:B`. Solo: `@300:RIGHT,@360:A` (Training preselected).
  Training `@460:A`; Stadium `@460:LEFT,@520:A` (Target preselected; Home-Run +RIGHT, Multi-Man +2 RIGHT then A twice, Boss +3 RIGHT);
  Events `@460:LEFT,@500:LEFT,@560:A` then `scSelEvent#1` A taps; All-Star `LEFT,LEFT,UP,A`; Classic `LEFT,LEFT,UP,UP,A`.
- Special Versus (from Versus submenu): `muMenuMain#1@200:RIGHT,@260:DOWN,@320:A`; options rows: RIGHT toggles, 8x DOWN to OK.
- Single-player CSS (scSelctCharacter#2): `@300-700:SX-100+SY-100,@720-729:SX100,@740-776:SY100,@800:A,@900:START,@1000:START` (Mario).
Results: every mode reaches its match and end screen (scGameover / scVsResult / scPrizeInfo).
- SSE: Solo `@460:UP,@520:A`; `scAdvName#1@200:UP` (New) + A taps every 90 to 1700; `scAdvVisual#1` A taps from 2300 (after the 1083-frame movie, picks the fighter) -> scMelee (Midair Stadium) -> scAdvGameover. To win fight 1: `scMelee#1@<t>-<t+3>:SX-100+A` for t = 300..5000 step 20; then `scAdvVisual#2..6` A taps every 90 from 300 -> scMelee#2 (Primid ambush).
