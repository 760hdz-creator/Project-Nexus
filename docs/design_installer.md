# Project Nexus installer (build-on-the-player's-PC)

Nothing from Nintendo or the mod teams ships. The installer holds only our code and licensed third-party parts.
The launcher's **SET UP** button builds each game on the player's PC from their own files.

## Pieces
- `tools/package.py` -> `dist/ProjectNexus/` from an ALLOWLIST: git-tracked files (minus docs/screenshots, regress
  scripts, CLAUDE/STATE), `records/` (hook records + mod hash manifests), decomp `config/RSBE01_02` (CC0), wit
  (GPLv2, source link in external/wit/SOURCE.txt), Aurora headers/libs/DLLs (MIT) + `licenses/`, prebuilt
  `launcher.exe`, `pm_net.exe`, `steam_api64.dll`, `SDL3.dll`, embedded Python 3.15 (`python/`, `._pth` += `../tools`).
  Aborts if a FORBIDDEN pattern (dol/rel/pac/gct/elf/generated/Disc/assets/projectm.exe...) is staged.
- `installer/nexus.iss` (Inno Setup 6, `%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe`): per-user install to
  `%LOCALAPPDATA%\Project Nexus` (must stay writable: builds land there). Task "buildtools" runs
  `installer/install_toolchain.ps1` elevated: VC++ redist, VS 2022 Build Tools (VCTools workload
  --includeRecommended: MSVC, Windows SDK, CMake, Ninja), LLVM 23.1.4 (same clang as the dev box). All from
  their makers' servers. Uninstall removes built output, keeps `nand/` (saves).
- `tools/nexus_build.py --game brawl|pplus|rex [--wbfs X] [--mod DIR]`: wit extract -> sha1 vs decomp
  `build.sha1` -> mod copy to the fixed SD root + sha1 vs `records/<game>_files.sha1` -> vcvars env via vswhere ->
  XenonRecomp build (once) -> prelink (ports of prelink_pplus.sh / prelink_rex.sh) -> XenonRecomp -> cmake/ninja
  `projectm`. Jobs = min(cores, RAM/2 GB). Progress lines `## `, failure `ERROR: ` (launcher shows both).
  `--check`, `--make-manifest pplus|rex` (dev box, after a mod update).
- Launcher: cards say "Set up: needs ..."; button SET UP -> SDL file dialog (disc) -> folder dialog (mod, the
  folder holding `<mod>/pf` is searched under the pick) -> build process (logs/setup_<id>.log).

## Updates (launcher "Updates..." panel, runtime/launcher/updater.h)
- Version lives in `VERSION` (installer AppVersion, launcher, game build stamp runtime/<build>/nexus_version.txt).
- Launcher checks `https://git.8gramlabs.com/api/v1/repos/8gramlabs/Project-Nexus/releases/latest` at start (404 = no
  release = up to date). Newer tag -> green "Update available!" -> downloads the release's `ProjectNexus-Setup*.exe`
  asset to %TEMP%, runs it `/SILENT /CLOSEAPPLICATIONS /MERGETASKS="!buildtools" /DIR=<root>`, quits; the installer
  starts the new launcher (`Check: WizardSilent`). Games stamped with an older version show UPDATE GAME: a rebuild
  that only recompiles changed files (nexus_build swaps in generated files whose bytes changed).
- Dev testing: PM_UPDATE_REPO=<owner/repo>, PM_UPDATE_ASSET=<asset prefix> (verified 2026-11-13 against
  8gramlabs/TCSCC-Recomp v0.1.7: check, notes, 89 MB download).

## Release steps
1. `python -I tools/package.py` (needs `git add` of new tracked files first: it stages the index).
2. `"%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe" installer\nexus.iss` -> `dist/ProjectNexus-Setup-<ver>.exe`.
3. Test in Windows Sandbox (clean PC) before sharing.
4. New version: bump `VERSION`, steps 1-2, tag `v<ver>`, then publish the installer on the forge (the launcher
   updates from there) and GitLab: `tea release create --login forge --repo 8gramlabs/Project-Nexus --tag v<ver>
   --title v<ver> --note "<notes>" --asset dist/ProjectNexus-Setup-<ver>.exe` and `glab release create v<ver>
   dist/ProjectNexus-Setup-<ver>.exe`. Release notes show in the launcher's Updates panel.
5. Linux (same version): rebuild runtime/build_linux launcher + pm_net and recomp/build_linux XenonRecomp in WSL,
   `python -I tools/package.py --linux` -> `dist/ProjectNexus-Linux-<ver>.tar.gz`, and attach it to both releases
   (second `--asset` for tea, second file for glab). The Linux launcher finds it by the `ProjectNexus-Linux` prefix.

## Verified
- 2026-11-13: clean staged tree, embedded Python: WBFS -> extract -> hashes ok -> recompiler -> prelink ->
  generated C++ bit-identical to the dev tree (366/366 files, brawl.elf same).

- 2026-11-13: clean staged tree, PATH stripped to System32: P+ and REX (mod picked as the parent download folder)
  -> copy + mod hashes ok -> generated_pplus / generated_rex identical to dev; regress pplus_vs + rex_vs reach
  match #2. Launcher SET UP (button click) -> build -> Done. Fixes found by it: app-local VC++/Aurora DLLs next to
  launcher.exe, vcvars env keys uppercased (cmd prints `Path`), LLVM is an .msi (no .exe asset), stdin=DEVNULL.

## Open
- Not run on a clean PC: install_toolchain.ps1 (VS Build Tools + LLVM msi) and the file dialogs. Test in Windows
  Sandbox or a friend's PC.
- Shipped launcher.exe embeds runtime/res/local icon (user art) when built on the dev box.
- Records (`records/*_rec.txt`) contain a few P+/REX code words (W lines): ask the mod teams before a public release.
- Re-record + `--make-manifest` whenever a mod release changes.
