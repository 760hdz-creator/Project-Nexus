# RecompLauncher

`recomplauncher.json` (repo root) ships at the top of the Windows zip and the Linux tarball (tools/package.py). Guide:
https://github.com/elripalda/RecompLauncher, docs/ADD-SUPPORT.md + DEVELOPERS.md. Keep it in step with settings.ini.

- One program, our launcher (Linux: ProjectNexus.sh starts it). Opt-in arguments:
  - `--prepare --wbfs=<image> [--pplus=<download>] [--rex=<download>]`: no window, runs `tools/nexus_build.py --prepare`,
    which prints `progress 0.4 Text` lines. Builds the games whose files were given, plus every game built before; Brawl
    too when no mod was given. A game already built by this version is skipped. Last file written: `runtime/prepared.txt`.
  - `--play brawl|pplus|rex` with `RECOMPLAUNCHER=1`: no window of ours, waits, returns the game's exit code (2 = not set
    up). Windows ends the game when the launcher ends (job object); Linux sends it SIGTERM. Full screen in Big Picture.
- `RECOMPLAUNCHER=1` turns our own update check off. Without it nothing changes.
- Everything stays in the install folder, as in a normal install: built games, `Disc/`, `nand/`, `settings.ini`, `logs/`.
- `folders.game` must not be `{install}` itself: RecompLauncher then ignores `keeps_copy`. `Disc/` is what we keep.
- settings.ini and launcher.ini are written by `--prepare` when missing: RecompLauncher copies the `key=value` style from
  the file, and our readers do not accept spaces around `=`.
- `check.ids` reads the disc ID from .wbfs too, but not the revision: nexus_build.py checks that. No `dumps` (no verified
  Redump values).
- Never `--play` with projectm directly: its default watchdog ends it after 15 s.
