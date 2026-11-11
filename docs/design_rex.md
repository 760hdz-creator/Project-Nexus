# Super Smash REX (0½ Hotfix 1) port

REX is Project+ based plus BrawlEx (`pf/module/bx_fighter.rel`, module ID 128), ~130 fighters.
Build: `sh tools/prelink_rex.sh` then `tools\build_runtime_rex.bat` (CMake `-DPM_REX=ON`, out
`runtime/build_rex/`, generated code `generated_rex/`, image `assets/rex.*`).

## Inputs prelink takes from REX
- `pf/module` overlay, plus modules REX packs into system pacs (OverlayCommon modules load from the
  pacs, not the module folder): `common2.pac` -> sora_melee, `common3.pac` -> sora_menu_sel_char
  (loads the CSS roster `pf/BrawlEx/css.bx` to 0x9012C800) and sora_menu_name. `tools/pac_rels.py`
  extracts the ones that differ from vanilla. P+ also ships its own sora_menu_name in common3.pac.
- `--fixed` console addresses for OverlayCommon modules and for bx_fighter
  (`128=817B75C0:817DA3E0`, in the BrawlEX heap): REX Gecko codes read BrawlEx tables at its console
  data addresses (fighter slot info 817B96C0, cosmetic info 817D2C60).
- Patched-in-place modules (same .text size, <2% words changed: REX sora_menu_sel_char) keep the
  vanilla function bounds (`same_sections`).
- Module code that `b`'s into its own .data (REX hides hook blocks in sora_menu_sel_char .data at
  806A1FB0-806A2100) becomes a splice like a Gecko C2 (`module_data_splices`). Blocks at
  806A1FB0/806A1FE0/806A2070 are not referenced (dead).
- `config/rex_splits.txt`: runtime-found mid-function entry points.

## Runtime code patching (BrawlEx) -> toggles
REX patches code at run time in three ways; static recompile handles each:
- Syringe hooks (`b tramp` over a site): splices (record `S`/`O` lines).
- BrawlEx patch sets (sora_melee/DOL words, applied on CSS entry and restored for the match) and
  the fighter modules' `_prolog` self-patch tables (`module_self_patches` in prelink: table at
  `lis r8/addi r8` before `cmpwi r3,0xD8A`; r6 = [T] = the module's kind, static; 0xD8A entries copy
  bytes to dst + esz*r6, a final 0x1D8A stores r6 halfwords at listed addresses). Writes into the
  module itself are baked; code words they change in other modules (every EX fighter patches
  sora_melee its own way) plus the Syringe record `W` code words become toggles: the recompiler
  emits every known version and picks by the word in RAM (`config toggle_file_path`,
  `<image>.toggles.bin`); an unknown word runs the original and logs `[toggle]` once.
- BrawlEx jump tables swapped into sora_melee switches: record `W` data words (baked) whose
  entries become jump targets; toggled branch targets get labels too.
- Debug: `PM_WATCH_MODCODE=1` write-protects fighter module code at link (first code patch faults
  with its writer).

## Records (re-take when homes or codes change)
1. Gecko: run with `PM_GECKO_RECORD=assets/rex.gecko_rec.txt` (build that already has the codehandler
   baked: module-load hooks get recorded), re-prelink. Twice from scratch.
2. Syringe + BrawlEx: run to the CSS with `PM_RAMDUMP=<f>` (writes MEM1, `<f>.mem2`, `<f>.home`), then
   `python -I tools/syringe_rec.py assets/rex.elf <f> --writes assets/rex.gecko_rec.txt > assets/rex.syringe_rec.txt`.
   - `S`/`O`: Syringe hooks (3 at CSS). Their `bl hook` to plugins at homes 0x83F0xxxx wrapped
     (>32 MB from the heap trampoline): prelink rewrites them to `bla` (absolute, 0x8xxxxxxx).
   - `W`: other code words changed at run time (BrawlEx bx_fighter repoints table loads and patches
     loops in DOL and resident modules, ~660 words), plus entries of jump tables BrawlEx swaps in
     (sora_melee bctr 80896E1C / 8091385C -> tables in bx_fighter data).
   - `H`: hash of module homes; prelink stops with STALE when the layout moved.
   - Re-take with `--merge assets/rex.syringe_rec.txt` (the old record wins where both have a word:
     baked words no longer show in the diff, and a relinked module shows vanilla words again).
     Current record: CSS + match start.

## Gecko engine notes
- The codehandler aligns 16/32-bit writes: REX/P+ MyMusic `op addi r27,r27,0x10 @ $8007935A`
  lands at 80079358 (was corrupting two instructions).
- BOOST.GCT C0 blocks are recompiled too; C0 called with r31 = 0x80000000.

## Bring-up log
- CSS null ResFile (MenSelchrFaceA_TopN): roster count read from 0x9012C80C was 0 (css.bx never
  loaded: vanilla sora_menu_sel_char) -> common3.pac overlay.
- Main menu BGM crash: Gecko block bctr into 801C7484 -> split (same as P+).
- initProc r30/r1 garbage: `b 806A2030` into .data emitted `ERROR; return` (frame leaked) ->
  module data splices. Found with an r1/r30 trace around callees and `PpcLrMismatch`.
- getNumCharColor out of range (REX ids > 0x3F): BrawlEx code writes -> Syringe record `W` lines.
- Syringe hook call to 0xFFF0C09C: recompiler sign-extended the `bla` field -> unsigned.
- "NONE" pointer at 817D2C68: bx_fighter ran at its home, REX codes read its console address -> fixed.
- Match start: `8087431C` split (as P+); `#failed create instance` for EX kinds: fighter modules
  self-patch their kind in `_prolog` -> `module_self_patches`; BrawlEx sora_melee patch sets are
  toggled per scene -> toggles instead of baked words.
- 2026-11-10: VS cycle runs (title -> menu -> CSS -> stage -> match -> results -> CSS -> match),
  EX fighters as CPU. Regress case `rex_vs` (tools/regress/rex_vs.script).
