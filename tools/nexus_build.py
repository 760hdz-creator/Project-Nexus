"""Project Nexus: build one game on this PC from the user's own files.

Nothing from Nintendo or the mod teams ships with Project Nexus. This script takes the user's Brawl
disc image (and optionally their Project+ / REX download), checks every file against known hashes,
then runs the same pipeline as the dev box: wit extract -> prelink -> XenonRecomp -> game library (game_lib.py).

Usage (from anywhere; paths are relative to the install root):
  python -I tools/nexus_build.py --game brawl|pplus|rex [--wbfs <image>] [--mod <download>] [--jobs N]
    --mod: the mod's .zip/.rar/.7z download, its extracted folder, or any file inside that folder
  python -I tools/nexus_build.py --prepare [--wbfs=<image>] [--pplus=<download>] [--rex=<download>]
    the setup step of RecompLauncher (docs/recomplauncher.md): builds what is missing or from another version,
    "progress 0.4 Text" lines
  python -I tools/nexus_build.py --check            (print what is present / missing, exit 0)
  python -I tools/nexus_build.py --make-manifest pplus|rex   (dev box: write records/<game>_files.sha1)

Output: runtime/<build dir>/game.dll (Linux: build_linux*/game.so), loaded by the prebuilt projectm there. Launcher reads "## <step>", "%% <percent>"
and "ERROR: <text>" lines from our stdout.
"""
import errno
import hashlib
import os
import re
import shutil
import subprocess
import sys
import traceback
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # python -I leaves our folder out
import game_lib

ROOT = Path(__file__).resolve().parent.parent
DISC = ROOT / "Disc" / "DATA"
WRONG_DISC = DISC.with_name("DATA_wrong")
DECOMP = ROOT / "external" / "brawl-decomp" / "config" / "RSBE01_02"
RECORDS = ROOT / "records"
IS_WIN = os.name == "nt"
EXE = ".exe" if IS_WIN else ""
# wit (disc reader) and 7-Zip (mod downloads) ship in external/ on both systems, so no distro package is needed
# (SteamOS, Bazzite, Arch and Fedora have none; forge #6/#9). A wit on PATH is the fallback on Linux.
_WIT_LINUX = ROOT / "external" / "wit" / "wit-v3.05a-r8638-x86_64" / "bin" / "wit"
WIT = ROOT / "external" / "wit" / "wit-v3.05a-r8638-cygwin64" / "bin" / "wit.exe" if IS_WIN else \
    (str(_WIT_LINUX) if os.access(_WIT_LINUX, os.X_OK) else shutil.which("wit"))
RECOMP_BUILD = ROOT / "recomp" / ("build" if IS_WIN else "build_linux")
RECOMP_EXE = RECOMP_BUILD / "XenonRecomp" / ("XenonRecomp" + EXE)
SEVENZIP = ROOT / "external" / ("7zip/7z.exe" if IS_WIN else "7zip-linux/7zz")  # 7-Zip 25.01 (LGPL + unRAR license)
ARCHIVES = (".zip", ".rar", ".7z")
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)  # never flash a console window
PY = [sys.executable, "-I"]
FIXED = "27=8070A940:80B84DC0,1=806BB480:80708C40,11=806B08C0:806BB380,18=806A3A60:806B07E0," \
        "10=80682800:806A3960,17=80680C40:80682720,16=80673FA0:80680AA0"

# SD roots under ROOT (must match PM_MOD_SD in runtime/CMakeLists.txt) and the mod folder on that SD.
_B = "build" if IS_WIN else "build_linux"  # Windows and Linux builds can share one tree (WSL dev box)
GAMES = {
    "brawl": {"name": "Super Smash Bros. Brawl", "build": _B, "cmake": []},
    "pplus": {"name": "Project+ v3.2.1", "build": _B + "_pplus", "cmake": ["-DPM_PPLUS=ON"],
              "sd": "Project+.v3.2.1.Wii/Project+ v3.2.1 (Wii)", "mod": "Project+"},
    "rex": {"name": "Super Smash REX 0\u00bd Hotfix 1", "build": _B + "_rex", "cmake": ["-DPM_REX=ON"],
            "sd": "REX Release 0\u00bd Hotfix 1 - Wii/REX Release 0\u00bd Hotfix 1 - Wii", "mod": "rex_"},
}
GAME_EXE = "projectm" + EXE
BLOCKED = ("Windows Security blocked {} (a false positive on a freshly built program). "
           "Allow it in Windows Security > Virus & threat protection > Protection history, then press SET UP again.")


# --prepare: "progress <0-1> <text>" lines for RecompLauncher instead of "## " and "%% ".
# base/span = this game's part of the whole run.
_prep = {"on": False, "base": 0.0, "span": 1.0, "pct": 0, "text": ""}


def prep_line():
    print(f"progress {_prep['base'] + _prep['span'] * _prep['pct'] / 100:.3f} {_prep['text']}", flush=True)


def step(msg):
    if _prep["on"]:
        _prep["text"] = msg
        return prep_line()
    print("## " + msg, flush=True)


def disk_full():
    try:
        return shutil.disk_usage(ROOT).free < 200 << 20
    except OSError:
        return False


def fail(msg):
    if disk_full():  # wit, 7-Zip and clang only say that they failed
        msg += " The disk is full: free some space and press the button again."
    print("ERROR: " + msg, flush=True)
    sys.exit(1)


def fail_os(e):
    """A file or program error nothing handled: the launcher shows the ERROR line, the log keeps the traceback."""
    traceback.print_exc()
    if e.errno == errno.ENOSPC and not disk_full():
        fail("The disk is full: free some space and press the button again.")
    if getattr(e, "winerror", 0) == 225:  # ERROR_VIRUS_INFECTED
        fail(BLOCKED.format("a build program"))
    fail(f"{e}. Close other programs that use this folder (or allow it in your antivirus) and press the button again.")


def sha1(p):
    h = hashlib.sha1()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


_last_pct = [-1]


def progress(pct):
    """Overall progress for the launcher's bar: lines '%% <0-100>'."""
    p = int(max(0, min(100, pct)))
    if _prep["on"]:
        p = max(p, _last_pct[0])  # wit counts to 100% more than once
    if p != _last_pct[0]:
        _last_pct[0] = p
        if _prep["on"]:
            _prep["pct"] = p
            return prep_line()
        print(f"%% {p}", flush=True)


# Phase ranges of the overall bar (compile is most of the time).
PHASE = {"tools": (0, 8), "extract": (8, 16), "mod": (16, 19), "prelink": (19, 23), "recomp": (23, 27),
         "compile": (27, 100)}
_RE_PCT = re.compile(rb"(\d{1,3})%")          # wit "NN% copied", 7-Zip "NN% ..."
_RE_NINJA = re.compile(rb"^\[(\d+)/(\d+)\]")  # ninja "[n/m] ..."


def phase_report(phase):
    """Progress callback (0..1) that moves the overall bar inside a phase."""
    lo, hi = PHASE[phase]
    return lambda f: progress(lo + (hi - lo) * f)


def run(cmd, env=None, cwd=ROOT, log=None, phase=None):
    """Runs cmd; output to log (or ours). phase = PHASE key: its sub-progress (percent lines or ninja [n/m])
    moves the overall bar."""
    print("> " + " ".join(str(c) for c in cmd), flush=True)
    if env and not Path(str(cmd[0])).is_absolute():  # Windows looks up the exe on OUR PATH, not env's
        cmd = [shutil.which(str(cmd[0]), path=env["PATH"]) or cmd[0], *cmd[1:]]
    lo, hi = PHASE[phase] if phase else (0, 0)
    out = open(log, "wb") if log else None
    try:
        p = subprocess.Popen([str(c) for c in cmd], cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             stdin=subprocess.DEVNULL, creationflags=NO_WINDOW)
    except OSError as e:
        if getattr(e, "winerror", 0) == 225:  # ERROR_VIRUS_INFECTED: Defender blocked our freshly built tool
            fail(BLOCKED.format(Path(str(cmd[0])).name))
        raise
    buf = b""
    while True:
        chunk = p.stdout.read1(4096) if hasattr(p.stdout, "read1") else p.stdout.read(4096)
        if not chunk:
            break
        if out:
            out.write(chunk)
        else:
            sys.stdout.buffer.write(chunk)
            sys.stdout.flush()
        if phase:
            buf += chunk
            parts = re.split(rb"[\r\n\b]", buf)
            buf = parts.pop()
            for line in parts:
                m = _RE_NINJA.match(line.strip())
                if m and int(m.group(2)):
                    progress(lo + (hi - lo) * int(m.group(1)) / int(m.group(2)))
                elif (m := _RE_PCT.search(line)) and int(m.group(1)) <= 100:
                    progress(lo + (hi - lo) * int(m.group(1)) / 100)
    rc = p.wait()
    if out:
        out.close()
    if rc:
        fail(f"{Path(str(cmd[0])).name} exited with {rc}" + (f" (log: {log})" if log else ""))
    if phase:
        progress(hi)


# ---------------------------------------------------------------- inputs

def disc_entries():
    """(path under Disc/DATA, sha1) for main.dol + every REL in the decomp's build.sha1."""
    out = []
    for line in (DECOMP / "build.sha1").read_text().splitlines():
        if not line.strip():
            continue
        h, p = line.split()
        name = Path(p).name
        out.append((Path("sys") / "main.dol" if name == "main.dol" else Path("files") / "module" / name, h))
    return out


def disc_ok(verbose=False, disc=None):
    disc = disc or DISC
    bad = []
    for rel, h in disc_entries():
        f = disc / rel
        if not f.exists() or sha1(f) != h:
            bad.append(str(rel))
    if verbose and bad:
        print(f"   {len(bad)} disc files missing or different, first: {bad[0]}")
    return not bad


def extract_disc(wbfs):
    if disc_ok():
        step("Brawl files already extracted and verified")
        return
    if not wbfs:
        if DISC.exists():
            # Wrong files from an older version (forge #12). The launcher asks for a disc image only when Disc/DATA
            # has none, so move them aside (never delete on a guess): the next SET UP shows the file picker again.
            shutil.rmtree(WRONG_DISC, ignore_errors=True)
            DISC.rename(WRONG_DISC)
            fail("The Brawl files in Disc/DATA are not Super Smash Bros. Brawl USA Rev 2 (RSBE01, rev 2); they were moved to "
                 f"Disc/{WRONG_DISC.name}. Press SET UP again and pick the right disc image.")
        fail("Brawl files are missing. Pick your Super Smash Bros. Brawl (USA) disc image (.wbfs/.iso).")
    wbfs = Path(wbfs)
    if not wbfs.exists():
        fail(f"disc image not found: {wbfs}")
    if wbfs.suffix.lower() in (".rvz", ".gcz"):
        fail(f"{wbfs.suffix} images are not supported. In Dolphin: right-click the game > Convert File... > "
             "Format ISO, then pick the .iso here.")
    if not WIT:
        fail("wit (the disc reader) is missing. Install Project Nexus again.")
    step(f"Extracting {wbfs.name} (1-3 min)")
    tmp = ROOT / "Disc" / "_extract"
    shutil.rmtree(tmp, ignore_errors=True)
    # The Windows wit is a Cygwin program: without a UTF-8 locale it garbles paths with accents or other scripts.
    run([WIT, "extract", "--psel", "DATA", "--overwrite", "--progress", wbfs, tmp],
        env={**os.environ, "LC_ALL": "en_US.UTF-8"} if IS_WIN else None, log=ROOT / "logs" / "build" / "extract.log", phase="extract")
    # wit puts the partition either straight into tmp or into tmp/DATA.
    src = tmp if (tmp / "sys" / "main.dol").exists() else tmp / "DATA"
    if not (src / "sys" / "main.dol").exists():
        fail("wit did not produce sys/main.dol: is this a Brawl disc image?")
    # Check before it becomes Disc/DATA: a wrong disc must not stick (forge #12).
    step("Checking the disc against known hashes")
    if not disc_ok(verbose=True, disc=src):
        shutil.rmtree(tmp, ignore_errors=True)
        fail("This disc image is not Super Smash Bros. Brawl USA Rev 2 (RSBE01, rev 2). Only that version works.")
    shutil.rmtree(DISC, ignore_errors=True)
    src.rename(DISC)
    shutil.rmtree(tmp, ignore_errors=True)
    shutil.rmtree(WRONG_DISC, ignore_errors=True)


def mod_manifest_files(game):
    """Files the prelink reads from the mod folder (relative to the SD root)."""
    sd = ROOT / GAMES[game]["sd"]
    mod = sd / GAMES[game]["mod"]
    files = []
    for pat in ("pf/module/*.rel", "pf/plugins/*.rel", "pf/system/common2.pac", "pf/system/common3.pac"):
        files += mod.glob(pat)
    files += [p for p in mod.rglob("*") if p.suffix.lower() == ".gct"]
    return sorted({p.relative_to(sd).as_posix() for p in files})


def mod_ok(game, verbose=False):
    sd = ROOT / GAMES[game]["sd"]
    man = RECORDS / f"{game}_files.sha1"
    bad = []
    for line in man.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        h, p = line.split(" ", 1)
        f = sd / p
        if not f.exists() or sha1(f) != h:
            bad.append(p)
    if verbose and bad:
        print(f"   {len(bad)} mod files missing or different, first: {bad[0]}")
    return not bad


def find_sd_root(pick, mod):
    """The folder that holds <mod>/pf. pick = a folder (searched down: download layouts nest it) or any file
    inside the extracted download (its folders are searched up)."""
    pick = Path(pick)
    if pick.is_file():
        for anc in pick.parents:
            if (anc / mod / "pf").is_dir():
                return anc
        pick = pick.parent
    if (pick / mod / "pf").is_dir():
        return pick
    for p in pick.rglob("pf"):
        if p.is_dir() and p.parent.name == mod:
            return p.parent.parent
    return None


def unpack(archive, dest):
    """Unpacks a mod download with the bundled 7-Zip (zip/rar/7z), progress in the 'mod' phase."""
    shutil.rmtree(dest, ignore_errors=True)
    dest.mkdir(parents=True)
    exe = SEVENZIP if SEVENZIP.exists() else (shutil.which("7z") or shutil.which("7zz"))
    if exe:
        run([exe, "x", "-y", "-bsp1", f"-o{dest}", archive], log=ROOT / "logs" / "build" / "unpack.log", phase="mod")
    elif archive.suffix.lower() == ".zip":
        import zipfile
        with zipfile.ZipFile(archive) as z:
            z.extractall(dest)
    else:
        fail(f"cannot unpack {archive.suffix}: 7-Zip is missing. Install Project Nexus again.")


def install_mod(game, pick):
    g = GAMES[game]
    dest = ROOT / g["sd"]
    if mod_ok(game):
        step(f"{g['name']} files already in place and verified")
        return
    if not pick:
        fail(f"{g['name']} files are missing. Pick your {g['name']} (Wii) download (.zip/.rar/.7z) or its folder.")
    pick = Path(pick)
    if not pick.exists():
        fail(f"not found: {pick}")
    tmp = None
    if pick.is_file() and pick.suffix.lower() in ARCHIVES:
        step(f"Unpacking {pick.name} (1-3 min)")
        tmp = ROOT / "_unpack" / game
        unpack(pick, tmp)
        pick = tmp
    src = find_sd_root(pick, g["mod"])
    if not src:
        if tmp:
            shutil.rmtree(tmp, ignore_errors=True)
        fail(f"no '{g['mod']}/pf' folder in {pick}. Pick the {g['name']} Wii download.")
    if src.resolve() != dest.resolve():
        shutil.rmtree(dest, ignore_errors=True)
        dest.parent.mkdir(parents=True, exist_ok=True)
        if tmp:  # our own unpack: move instead of copy
            src.rename(dest)
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            step(f"Copying {g['name']} files (this can take a minute)")
            shutil.copytree(src, dest)
    progress(PHASE["mod"][1])
    step(f"Checking {g['name']} against known hashes")
    if not mod_ok(game, verbose=True):
        fail(f"These files are not {g['name']}. Only that exact release works.")


# ---------------------------------------------------------------- toolchain

def default_jobs():
    """Ninja jobs: one per core, capped at one per 2 GB of RAM (generated files are large)."""
    cores = os.cpu_count() or 4
    if not IS_WIN:
        try:
            return max(1, min(cores, os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES") // (2 << 30)))
        except (ValueError, OSError):
            return max(1, cores // 2)
    try:
        import ctypes

        class MS(ctypes.Structure):
            _fields_ = [("len", ctypes.c_ulong), ("load", ctypes.c_ulong), ("total", ctypes.c_ulonglong),
                        ("avail", ctypes.c_ulonglong), ("a", ctypes.c_ulonglong), ("b", ctypes.c_ulonglong),
                        ("c", ctypes.c_ulonglong), ("d", ctypes.c_ulonglong), ("e", ctypes.c_ulonglong)]
        m = MS()
        m.len = ctypes.sizeof(MS)
        ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
        return max(1, min(cores, int(m.total // (2 << 30))))
    except Exception:
        return max(1, cores // 2)


# ---------------------------------------------------------------- pipeline

def copy_records(game):
    """Hook records (taken from runs on the dev box) -> assets/, where prelink and the runtime read them."""
    for p in RECORDS.glob(f"{game}.*"):
        shutil.copy2(p, ROOT / "assets" / p.name)


def prelink(game):
    a = ROOT / "assets"
    a.mkdir(exist_ok=True)
    copy_records(game)
    if game == "brawl":
        run(PY + [ROOT / "tools/prelink.py", DISC, DECOMP, a / "brawl.elf"])
        return
    sd = Path(GAMES[game]["sd"])
    md = sd / GAMES[game]["mod"]
    if game == "pplus":
        pd = Path("Project+.v3.2.1.Wii")
        extra = pd / "extra_rels"
        (ROOT / extra).mkdir(parents=True, exist_ok=True)
        run(PY + [ROOT / "tools/pac_rels.py", md / "pf/system/common3.pac", DISC, pd / "common3_rels"])
        run(PY + [ROOT / "tools/brawl_arc.py", md / "pf/system/common2.pac", "15", extra / "sy_core.rel"])
        for p in (ROOT / md / "pf/plugins").glob("*.rel"):
            shutil.copy2(p, ROOT / extra / p.name)
        run(PY + [ROOT / "tools/prelink.py", DISC, DECOMP, a / "pplus.elf",
                  "--overlay", md / "pf/module", "--overlay", pd / "common3_rels", "--extra", extra,
                  "--fixed", FIXED, "--gecko", a / "pplus.gecko_rec.txt", md,
                  "--syringe", a / "pplus.syringe_rec.txt", "--split", "config/pplus_splits.txt"])
    else:
        sdp = sd  # pac RELs extracted next to rex_ on the SD root, as tools/prelink_rex.sh
        run(PY + [ROOT / "tools/pac_rels.py", md / "pf/system/common2.pac", DISC, sdp / "common2_rels"])
        run(PY + [ROOT / "tools/pac_rels.py", md / "pf/system/common3.pac", DISC, sdp / "common3_rels"])
        run(PY + [ROOT / "tools/prelink.py", DISC, DECOMP, a / "rex.elf",
                  "--overlay", md / "pf/module", "--overlay", sdp / "common2_rels", "--overlay", sdp / "common3_rels",
                  "--extra", md / "pf/plugins", "--fixed", FIXED + ",128=817B75C0:817DA3E0",
                  "--gecko", a / "rex.gecko_rec.txt", md, "--syringe", a / "rex.syringe_rec.txt",
                  "--split", "config/rex_splits.txt"])
        if not (a / "rex.splices.bin").exists():
            (a / "rex.splices.bin").write_bytes(b"\0\0\0\0")


def build(game, wbfs, mod, jobs):
    g = GAMES[game]
    logs = ROOT / "logs" / "build"
    logs.mkdir(parents=True, exist_ok=True)
    step(f"Building {g['name']}")
    for exe in (ROOT / "runtime" / g["build"] / GAME_EXE, RECOMP_EXE):
        if not exe.exists():
            fail(f"{exe.name} is missing." + (" If Windows Security removed it, it is listed in Virus & threat protection > "
                 "Protection history." if IS_WIN else "") + " Install Project Nexus again.")
    # Tools first: a missing tool fails in seconds, not after the 1-3 min disc extract.
    step("Checking the compiler")
    try:
        game_lib.compiler(step, phase_report("tools"))
    except game_lib.BuildError as e:
        fail(str(e))
    extract_disc(wbfs)
    if game != "brawl":
        install_mod(game, mod)
    jobs = jobs or default_jobs()
    step("Linking the game modules (prelink, 1-2 min)")
    prelink(game)
    progress(PHASE["prelink"][1])
    step("Translating PowerPC code to C++ (XenonRecomp)")
    cfg = {"brawl": "brawl_config.toml", "pplus": "pplus_config.toml", "rex": "rex_config.toml"}[game]
    gen = ROOT / {"brawl": "generated", "pplus": "generated_pplus", "rex": "generated_rex"}[game]
    # Generate into a scratch dir, then replace only files whose bytes changed: after an update ninja
    # recompiles just those (the config points at gen, so swap the dirs around the run).
    tmp = gen.with_name(gen.name + "_new")
    shutil.rmtree(tmp, ignore_errors=True)
    old = gen.with_name(gen.name + "_old")
    shutil.rmtree(old, ignore_errors=True)
    if gen.exists():
        import time
        for i in range(10):  # antivirus or an indexer can hold a file for a moment
            try:
                gen.rename(old)
                break
            except PermissionError:
                if i == 9:
                    fail(f"{gen.name} is in use by another program (a running build, antivirus, or an open file). "
                         "Close it or wait a minute, then press the button again.")
                time.sleep(3)
    gen.mkdir()
    try:
        # Relative to ROOT (cwd): XenonRecomp cannot open a path outside the PC's code page.
        run([RECOMP_EXE, "config/" + cfg, "recomp/XenonUtils/ppc_context.h"], log=logs / f"recomp_{game}.log",
            phase="recomp")
    except BaseException:  # failed or blocked (e.g. antivirus): put the previous generated code back
        shutil.rmtree(gen, ignore_errors=True)
        if old.exists():
            old.rename(gen)
        raise
    if old.exists():
        gen.rename(tmp)
        old.rename(gen)
        changed = 0
        for f in tmp.iterdir():
            dst = gen / f.name
            if not dst.exists() or dst.read_bytes() != f.read_bytes():
                shutil.copy2(f, dst)
                changed += 1
        for f in gen.iterdir():
            if not (tmp / f.name).exists():
                f.unlink()
        shutil.rmtree(tmp, ignore_errors=True)
        print(f"{changed} generated files changed", flush=True)
    step(f"Compiling ({jobs} jobs; a few minutes, the PC will be busy)")
    out = ROOT / "runtime" / g["build"]
    try:
        game_lib.build(game, gen, out, jobs, logs / f"game_{game}.log", step, phase_report("compile"))
    except game_lib.BuildError as e:
        fail(str(e))
    remove_old_build(out)
    (out / "nexus_version.txt").write_text(app_version() + chr(10))  # launcher: rebuild after an update
    step(f"Done: {g['name']} is ready")


def remove_old_build(out):
    """Versions up to 0.1.17 built the whole game with CMake here: several GB of objects nothing uses any more."""
    if (ROOT / ".git").exists():
        return  # dev tree: these are the runtime's own build files
    for name in ("CMakeFiles", "CMakeCache.txt", "build.ninja", "cmake_install.cmake", "CTestTestfile.cmake", "brawl_ppc.lib",
                 "libbrawl_ppc.a", "projectm.pdb", ".ninja_log", ".ninja_deps"):
        p = out / name
        if p.is_dir():
            shutil.rmtree(p, ignore_errors=True)
        else:
            p.unlink(missing_ok=True)


def built(game):
    """This game's build is complete and from this version."""
    out = ROOT / "runtime" / GAMES[game]["build"]
    v = out / "nexus_version.txt"
    return (v.exists() and v.read_text().strip() == app_version() and (out / game_lib.LIB).exists()
            and (ROOT / "assets" / f"{game}.elf").exists())


PREPARED = ROOT / "runtime" / "prepared.txt"  # recomplauncher.json: prepare.done


def prepare(wbfs, mods):
    """RecompLauncher's setup step: every game whose files were given or that was built before; Brawl when no mod was given."""
    _prep["on"] = True
    # RecompLauncher writes new keys in the file's own style; our readers need "key=value" without spaces.
    for name, text in (("settings.ini", "master=100\nmusic=100\nsfx=100\nnet_mode=smooth\nnet_delay=auto\ngfx_backend=auto\n"
                        "gfx_msaa=1\ngfx_aniso=16\ngfx_vsync=0\nwindow_size=1280x720\n"),
                       ("launcher.ini", "version=brawl\nfullscreen=0\n")):
        if not (ROOT / name).exists():
            (ROOT / name).write_text(text, newline="\n")
    before = [g for g in GAMES if (ROOT / "runtime" / GAMES[g]["build"] / "nexus_version.txt").exists()]
    # No mod given = Brawl's own card (its set-up may come after Project+'s or REX's).
    want = [g for g in GAMES if mods.get(g) or g in before or (g == "brawl" and not any(mods.values()))]
    todo = [g for g in want if not built(g)]
    if todo:
        PREPARED.unlink(missing_ok=True)
    for i, g in enumerate(todo):
        _prep.update(base=i / len(todo), span=1 / len(todo), pct=0)
        _last_pct[0] = -1
        build(g, wbfs, mods.get(g), 0)
    PREPARED.write_text(app_version() + "\n", newline="\n")
    print("progress 1 " + ("Ready to play" if todo else "Already built"), flush=True)


def app_version():
    v = ROOT / "VERSION"
    return v.read_text().strip() if v.exists() else "dev"


def check():
    print(f"brawl disc: {'ok' if disc_ok() else 'missing'}")
    for k in ("pplus", "rex"):
        print(f"{k} files: {'ok' if mod_ok(k) else 'missing'}")
    for k, g in GAMES.items():
        print(f"{k} build: {'ok' if (ROOT / 'runtime' / g['build'] / game_lib.LIB).exists() else 'missing'}")


def make_manifest(game):
    sd = ROOT / GAMES[game]["sd"]
    lines = [f"{sha1(sd / p)} {p}" for p in mod_manifest_files(game)]
    RECORDS.mkdir(exist_ok=True)
    (RECORDS / f"{game}_files.sha1").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"{len(lines)} files -> records/{game}_files.sha1")


def main():
    a = sys.argv[1:]

    def opt(name):
        joined = next((x[len(name) + 1:] for x in a if x.startswith(name + "=")), None)
        return joined or (a[a.index(name) + 1] if name in a else None)
    if "--check" in a:
        return check()
    if "--make-manifest" in a:
        return make_manifest(opt("--make-manifest"))
    game = opt("--game")
    prep = "--prepare" in a
    if not prep and game not in GAMES:
        fail("usage: nexus_build.py --game brawl|pplus|rex [--wbfs <image>] [--mod <folder>] [--jobs N]")
    # One build per install at a time: two builds share generated_* and the build dirs (a launcher UPDATE GAME
    # next to a running build failed renaming generated_rex). The OS drops the lock when this process exits.
    (ROOT / "logs").mkdir(exist_ok=True)
    lock = open(ROOT / "logs" / "build.lock", "a+")
    try:
        lock.seek(0)
        if os.name == "nt":
            import msvcrt
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        fail("Another game build is already running in this folder. Wait for it to finish, then press the button again.")
    try:
        if prep:
            return prepare(opt("--wbfs"), {g: opt("--" + g) for g in ("pplus", "rex")})
        build(game, opt("--wbfs"), opt("--mod"), int(opt("--jobs") or 0))
    except OSError as e:
        fail_os(e)


if __name__ == "__main__":
    main()
