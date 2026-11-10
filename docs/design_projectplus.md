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
