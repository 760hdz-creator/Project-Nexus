"""Make runtime/res/<game>/initial_pipeline_cache.db, the pipeline configs a new player's game compiles in the background.

Usage: python -I tools/pipeline_seed.py brawl|pplus|rex <cold.db> [<more.db> ...]
<cold.db>: the cache of one cold pass over that game's regress cases on the current build (empty folder, seeds
  moved away so they are not merged), e.g. for P+:
  PM_REGRESS_OUT=regress_out/cold_pplus PM_CACHE_DIR=$PWD/regress_out/cold_pplus/cache bash tools/regress.sh pplus_vs pplus_training pplus_sse
  Its rows keep their first frame, so the game warms them first, in the order a session needs them.
<more.db>: extra coverage, in that order (default: the developer's own cache, %APPDATA%/Project Nexus/pipeline_cache.db, Linux
  ~/.local/share/Project Nexus/pipeline_cache.db): stages and fighters the scripts never reach. Warmed last.

Why: Aurora compiles a pipeline the first time a draw needs it and skips that draw until it is ready. A new player's
first matches lost fighters, the HUD or textures for seconds (RecompLauncher report, P+, RTX 3050). With the seed
the game starts compiling everything at once, before the scene needs it. The rows are GX render state only.
Remake it after an Aurora update that changes the config version (rows of an old version are skipped).
"""
import os
import sqlite3
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAMES = ("brawl", "pplus", "rex")
LATE = 10_000_000  # frames added to the extra rows (a session would need ~46 h to reach them)


def default_source():
    if os.name == "nt":
        return Path(os.environ["APPDATA"]) / "Project Nexus" / "pipeline_cache.db"
    return Path.home() / ".local" / "share" / "Project Nexus" / "pipeline_cache.db"


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in GAMES:
        sys.exit(__doc__)
    out_path = ROOT / "runtime" / "res" / sys.argv[1] / "initial_pipeline_cache.db"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    sources = [Path(a) for a in sys.argv[2:]]
    if len(sources) == 1:
        sources.append(default_source())
    tmp = out_path.with_suffix(".tmp")
    tmp.unlink(missing_ok=True)
    out = sqlite3.connect(f"file:{tmp.as_posix()}", uri=True)
    first = sqlite3.connect(f"file:{sources[0].as_posix()}?mode=ro", uri=True)
    first.backup(out)  # same schema, tables and indexes as Aurora's own cache
    first.close()
    for k, src in enumerate(sources[1:], 1):
        out.execute("ATTACH DATABASE ? AS src", (f"file:{src.as_posix()}?mode=ro",))
        # Aurora warms in first_frame_used order: extra rows after every row the regress sessions use, each
        # extra source after the one before it.
        out.execute("INSERT OR IGNORE INTO pipeline_cache (type, hash, config_version, config_size, config, first_frame_used) "
                    "SELECT type, hash, config_version, config_size, config, first_frame_used + ? FROM src.pipeline_cache",
                    (k * LATE,))
        out.commit()
        out.execute("DETACH DATABASE src")
    out.commit()
    out.execute("PRAGMA journal_mode=DELETE")
    out.execute("VACUUM")
    rows = out.execute("SELECT count(*) FROM pipeline_cache").fetchone()[0]
    out.close()
    tmp.replace(out_path)
    early = sqlite3.connect(f"file:{sources[0].as_posix()}?mode=ro", uri=True).execute("SELECT count(*) FROM pipeline_cache").fetchone()[0]
    print(f"{out_path.relative_to(ROOT)}: {rows} pipelines ({early} from the cold pass first), {out_path.stat().st_size >> 20} MB")


if __name__ == "__main__":
    main()
