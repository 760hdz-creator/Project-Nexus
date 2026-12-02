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
  `lis r8/addi r8` before `cmpwi r3,0xD8A`; two layouts: A (98 modules) r6 = [T] = the module's
  kind, 0xD8A entries copy bytes to dst + esz*r6, one 0x1D8A entry; B (10, ft_bayonetta) 0xD8A not
  indexed, 0x1D8A entry i stores [T+4i]. 0x1D8A stores the halfword at listed address + d, d from
  the routine's `sth r6,d(r4)` (0 in 93 modules, 2 in 5: ft_chief `li r4,kind`). Writes into the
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
- 2026-11-11: Solo modes All-Star, Events (event 1 to its end), Stadium (Target Smash) run; regress
  cases rex_allstar / rex_events / rex_stadium. All-Star crashed on scSimpleResult: Gecko C2 at
  800EDD9C calls 80024E40 as `lis/ori r12; mtlr r12 (= site+4); lis/ori r12; mtctr r12; bctr`.
  The recompiler emitted a tail call + `return`, so fn_800EDAF0 left without its epilogue and
  gfTaskScheduler::process read its bucket pointer r30 = 4. Splice bctr with a constant mtlr
  target now = call + 32-bit lr check + goto (only this site; mtlr keeps the sign-extended lis value,
  so a 64-bit compare always failed and returned). Found with `PM_TASK_CHECK=1` (gfTask::process
  returning with r14-r31/r1 changed). Also mid-match: block-local `bnel` (80561088 -> 805610D4) was
  an indirect call to a non-function (host jump to 0); bcl into its own block = lr + goto now, and
  block blr switches include bcl return points. Regress gate: the game prints
  bare `*****` banners (All-Star list); only `*** ` lines are runtime fatals.
- 2026-11-11 EX fighters as P1 (VS, CSS row 5/6 picks: Mega Man 131, Zero 103). Fixes: self-patch
  0x1D8A displacement/layouts (above; ft_chief's `li r4,0` opcode half was overwritten -> stage select
  crash); splice `bctr` into its own block (REX 80558930 float-op table via `bl; mflr`) switches over
  every block word (CPU Bayonetta crash at match start). Cursor: after the corner move, SX100 720-729
  + SY100 740-776 = Ness (row 2); SY100 740-767 = row 6 (Mega Man); ~6 reads per row.
- 2026-11-11 prelink: 0x1D8A address lists (ADDR32 into .text) were taken as function entries by
  discovery: 177 functions split at patched immediates (ft_chief `mr r31,r3 | li r4,kind`); merged
  back when the word before is not blr/b. PM_SELFPATCH_LOG=1 prints each table (layout, sth disp,
  kind, 1D8A sites). Layout B (10 modules) stores [T+4] = 0xCCCC (padding) for its 2nd entry as the
  file stands; unverified whether BrawlEx fills [T+4] in RAM before _prolog (check a PM_RAMDUMP).
- FIXED 2026-11-11 (guards, REX data gap): CPU Sora (kind 162) crashed ~1 match in 2. Cause: the CPU
  uses items (items on with a fresh save; REX is normally played items off). REX FitSoraMotionEtc.pac has
  17 item anims (vanilla ~41: no ItemSwing/ItemShoot 15D/161/162, ItemScope 163/164, ItemLauncher
  173, ...; names from FitSora.pac subaction table = vanilla order), and the Sora model has 100 bones
  while common item/effect code asks for node 0x66. Three crash paths: motion change (807216D4) stores
  anim 0 then AnmObjChr bind (fn_80199DF8) reads 0x14; setUpMtx(0x66) direct -> GetResNode past the
  node dict (reads past MEM2); setUpMtx with no virtual-node range matching reads an uninitialized
  stack slot. Guards in hle/pplus_compat.cpp (no effect with complete data): no-anim motion -> motion
  0's anim (skipping the bind alone left Sora stuck in the motion), null bind skipped, GetResNode
  bounds, setUpMtx slot pre-set to node 0. P1 Sora (specials, taunts) never hit it. 11 forced runs
  after: 0 crashes. Repro: `PM_FORCE_SLOT=1=162,3=162` + tools/regress/rex_vs.script, `PM_ANMCHR_LOG=1`
  logs each guard. Found with `PM_WATCH_ADDR=<guest>@<retrace>` (x64 data breakpoint, main.cpp).
- `gfPoolFree Error: Already free` (P+/REX): explained in hle/pplus_compat.cpp (sel_char and AsyncRSP
  both free the portrait buffers; gfPoolFree only reports).
- FIXED 2026-11-11 (guard, REX clone gap): CPU Blood (71) Final Smash crashed 1 match in 4 when it caught
  Mega Man. Blood is a Captain Falcon clone (ft_blood.rel keeps ft_captain's REL id 100); the victim
  status (sora_melee fn_27_18FB48 and 3 more sites, `li r4,9`) reads
  ftCommonDataAccesser::getData(9)[144], set only for kinds in the match -> null+0x90 (hardware would
  fault too). hle/pplus_compat.cpp: a null getData(kind) falls back to a loaded kind whose BrawlEx
  FighterConfig module has the same REL id (643 getData calls, many with constant kinds). 8 forced
  runs after: 0 crashes, Final completes. Repro: rex_ex_p1.script + PM_FORCE_SLOT=1=71,3=71.
- EX fighter sweep 2026-11-11 (`sh tools/rex_cpu_sweep.sh [slot...]`: each BrawlEx slot >= 64 forced as CPU,
  items on, 230 s, PM_SWEEP_JOBS parallel; summary per slot with guard hits): 105 slots, 0 crashes from the
  known gaps (guards hold). More missing bones (GetResNode guard): 102 (95 > 59), 118 (20 > 18), 127, 140
  (58/59 > 52), 162 Sora, 204 (95 > 65). Some runs stay in match #1 for 230 s (long matches, not hangs).
- FIXED 2026-11-11 (guard): rex_classic crash in REX Gecko C2 at sora_melee 80761624 (block 8055F560): it
  picks r8 by caller LR (807689A8 = original instruction only, 80762098 = r31, else r28) and reads
  [r8+12]; caller 80769234 (fn_27_5E214) has r28 = a vtable result (1) -> read 0xD (hardware would fault
  too). hle/pplus_compat.cpp: that caller with a non-pointer r28 takes the C2's original-instruction path.
- OPEN (2 of 105 sweep runs, 4 parallel; not reproduced in 10 more, slots 87 Navarre / 94 Daisy): item
  model construct (fn_801B0B40) returned null in itManager::createItemInstance -> soModelModuleImpl
  constructInstance -> fn_27_88E4 writes null+0x11C. Which item unknown; `PM_SCNMDL_LOG=1` logs the next
  one (allocator, ResMdl, caller).
- FIXED 2026-11-26 (fallback, forge #15): every match with Wario (any port, any costume) crashed at gameframe 92,
  guest write 0x11C in fn_27_88E4 (807132F8), right after "fighter instance create WARIOMAN". It is the Wario
  bike article's model: the resource module's model getter 8077A40C (called from 8071336C) asks archive 8
  (the article id accessor's default model and motion ids, vtable +48/+60, are both 8). Under REX nothing is
  ever loaded into archive 8, so ResFile, ResMdl and ScnMdl are null. Project+ gets archive 3 there = Wario's
  FitWarioMotionEtc.pac, whose first sub-archive (identical in REX; REX's MotionEtc is archive 5) holds the
  ItmWarioBike model. Not the cause (checked): the one-byte FitWarioMan.pac difference (0xAB9 6 vs 2), the
  ft_wario costume 6-11 branch REX patches off (cmplwi 6 -> 255 at .text+0x1994; its setters take pointers
  into FitWarioMan.pac, not archive ids), the kind-6 gate C2 8084D104 (same in P+), file paths (FitWarioMan<NN>
  is never requested; the C2 at 8082AFB0 skips the costume of a slot's second kind, and forcing it fails:
  FitWarioMan00.pac does not fit the heap). Where REX's archive 8 was meant to come from is not known.
  hle/pplus_compat.cpp HOOK(8077A40C): only at lr 8071336C and only when the default archive gives null, the
  loaded archive whose model file is a "WarioBike" brres is used. PM_ANMCHR_LOG prints "[anmchr] bike model".
  Debug added: PM_SD_LOG=2 (guest call chain per SD open; async thread, so it shows the I/O thread).
- 2026-11-26 FIXED (0.1.20, RecompLauncher report): black screen at the end of Classic/All-Star with a REX fighter that
  has no ending movie (Sol, 0xC7). REX CustomEnding.asm (C2 806C14E8, sora_scene) checks pf/movie/End_<name>.thp; when
  it is missing for an added fighter it stores `b 0x18` into 806C1524 (the scene's "movie done?" check) so the
  ending moves on, and stores the old word back on the next entry. The recomp kept the old check: no movie was
  opened, it never ended, nothing was drawn. tools/prelink.py now turns constant stores into code from C2 blocks
  (lis/ori constants, stw to an exec address) into toggles (REX: this one; P+: none). Debug (REX build):
  PM_SCENE_JUMP=<from>[#n]:<to> (setNextScene), PM_SCENE_JUMP_ARG=<n> (scene argument; scEnding reads the fighter id
  from its low half). Regress rex_ending_ex: CSS -> scEnding as 0xC7 -> A -> next scene.
- OPEN (Aurora/Dawn, only with 4-8 instances sharing the GPU, ~2 in 170 runs): the render worker blocks inside
  Dawn's D3D12 CreateBindGroup (aurora::webgpu::resample, encode_op); the main thread then waits in
  begin_frame -> acquire_frame_slot for good. No device loss (the callback would FATAL). Prebuilt
  webgpu_dawn.dll has no PDB, so Dawn's frames are unnamed (the "vulkan" names in dumps are nearest exports).
  Diagnostics: Aurora StallWatch logs "<wait> stalled 2 s (worker idle ...)" and pumps events; the
  watchdog dumps every host thread when the main stack does not move (PM_WATCHDOG_ALL=1 always).
- 2026-11-27 FIXED (0.1.21, RecompLauncher report, REX 0.1.20 log): main menu crash after leaving Training from stage
  select. REX's sora_menu_main hook (826E1730 b 8270B0A0) builds its call target over three instructions
  (lis r12 / ori r12,r12,0xE000 / ori r7,r12,0x24 / mtctr r7 / bctrl) into 8053E024, the middle of Gecko code block
  8053E000: no function there, host null call. prelink's module scan now resolves the ctr register backward
  (const_reg: lis/addis/addi/ori/oris/mr in straight-line code, 24 words); the only new split is 8053E024.
- 2026-11-27 (0.1.21, forge #15): REX data reads guest 014E0D74 (acCmdInterpreter::systemCmdFuncCall arg pointer
  without its 0x80000000 bit). Dolphin's non-MMU mode reads 0 there. Guest 0x00000000-0x017FFFFF is now committed
  no-access; the first read of a page logs "[mem] read of unmapped guest ..." and makes it a read-only zero page
  (memory.h LowZeroRead, Windows VEH / Linux x86_64 SIGSEGV). Writes still crash. PM_LOW_READ_FAULT=1 = old crash.
- 2026-12-01 (forge #15, real cause of the 014E0D74 / 014DFCB8 / 014EA288 reads): BOOST.GCT writes subroutine calls
  into Fighter.pac at fixed addresses every codehandler run ("06FAB434 00000008 00070100 80540F20", 30 slots). A run
  between the file's read and utRelocate's constructor makes those slots code pointer + base (base 80F9FC20:
  80540F20 -> 014E0B40); the next run fixes them, but the last fighter created at match start can run its first
  script in that frame. The codehandler now also runs right after every utRelocate::utRelocate (hle/gecko.cpp),
  so no such frame exists. Repro (about 1 in 3, only without PM_MENU_LOCK): rex_vs.script + PM_FORCE_SLOT=0=39,1=65,
  2=184,3=51 PM_FORCE_CPU=1,2,3. PM_PROBE_ADDR=<hex> logs a word after codehandler runs (debug).
