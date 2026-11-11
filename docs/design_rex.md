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
   - Taken at the CSS: BrawlEx patches applied later (match, fighter modules) are not in it yet.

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
