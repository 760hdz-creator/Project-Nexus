"""Project Nexus: build one game on this PC from the user's own files.

Nothing from Nintendo or the mod teams ships with Project Nexus. This script takes the user's Brawl
disc image (and optionally their Project+ / REX download), checks every file against known hashes,
then runs the same pipeline as the dev box: wit extract -> prelink -> XenonRecomp -> C++ build.

Usage (from anywhere; paths are relative to the install root):
  python -I tools/nexus_build.py --game brawl|pplus|rex [--wbfs <image>] [--mod <download>] [--jobs N]
    --mod: the mod's .zip/.rar/.7z download, its extracted folder, or any file inside that folder
  python -I tools/nexus_build.py --check            (print what is present / missing, exit 0)
  python -I tools/nexus_build.py --make-manifest pplus|rex   (dev box: write records/<game>_files.sha1)

Output: runtime/<build dir>/projectm(.exe), what the launcher starts (Linux: build_linux* dirs, system tools). Launcher reads "## <step>", "%% <percent>"
and "ERROR: <text>" lines from our stdout.
"""
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DISC = ROOT / "Disc" / "DATA"
WRONG_DISC = DISC.with_name("DATA_wrong")
DECOMP = ROOT / "external" / "brawl-decomp" / "config" / "RSBE01_02"
RECORDS = ROOT / "records"
IS_WIN = os.name == "nt"
EXE = ".exe" if IS_WIN else ""
# Windows ships wit + 7-Zip in external/. Linux ships wit too (official static x86_64 build: no distro package on
# SteamOS/Arch/Fedora, forge #6/#9) with a PATH fallback, and takes 7-Zip from the distro.
_WIT_LINUX = ROOT / "external" / "wit" / "wit-v3.05a-r8638-x86_64" / "bin" / "wit"
WIT = ROOT / "external" / "wit" / "wit-v3.05a-r8638-cygwin64" / "bin" / "wit.exe" if IS_WIN else \
    (str(_WIT_LINUX) if os.access(_WIT_LINUX, os.X_OK) else shutil.which("wit"))
RECOMP_BUILD = ROOT / "recomp" / ("build" if IS_WIN else "build_linux")
RECOMP_EXE = RECOMP_BUILD / "XenonRecomp" / ("XenonRecomp" + EXE)
SEVENZIP = ROOT / "external" / "7zip" / "7z.exe"  # 7-Zip 25.01 (LGPL + unRAR license): unpacks mod downloads
ARCHIVES = (".zip", ".rar", ".7z")
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)  # never flash a console window
PY = [sys.executable, "-I"]
# Linux build packages (Ubuntu/Debian names; same list as tools/build_linux.sh deps minus the Aurora-only ones).
# g++: libstdc++ headers for clang. 7zip-rar (multiverse): Debian's 7zip has no RAR codec; the mod downloads are .rar.
APT_PACKAGES = "clang g++ cmake ninja-build python3 7zip 7zip-rar"
TOOLS_HINT = ("Run the Project Nexus setup again with 'Install the build tools' checked. "
              "If that failed, see %TEMP%\\ProjectNexus_toolchain.log." if IS_WIN else
              f"Install the build tools: sudo apt-get update && sudo apt-get install {APT_PACKAGES} (Fedora/Arch: "
              "the same tools by their names there), then press the button again.")
# Bazzite, Fedora Atomic and other image-based systems: no apt, system packages need a reboot to layer. Build in a
# Distrobox instead (Bazzite ships it). Ubuntu 24.04 box: glibc 2.39, older than these hosts, so the built game also
# runs outside the box (Add to Steam, Gaming Mode).
DISTROBOX_HINT = ("This system is image-based (Bazzite, Fedora Atomic): build inside a Distrobox. In a terminal run: "
                  "distrobox create -n nexus -i ubuntu:24.04; distrobox enter nexus; then inside the box: "
                  f"sudo apt-get update && sudo apt-get install -y {APT_PACKAGES} zenity; then start ProjectNexus.sh "
                  "from that box and press the button again. See the README, section Linux.")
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


def step(msg):
    print("## " + msg, flush=True)


def fail(msg):
    print("ERROR: " + msg, flush=True)
    sys.exit(1)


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
    if p != _last_pct[0]:
        _last_pct[0] = p
        print(f"%% {p}", flush=True)


# Phase ranges of the overall bar (compile is most of the time).
PHASE = {"extract": (0, 12), "mod": (12, 16), "recompiler": (16, 19), "prelink": (19, 23), "recomp": (23, 27),
         "compile": (27, 100)}
_RE_PCT = re.compile(rb"(\d{1,3})%")          # wit "NN% copied", 7-Zip "NN% ..."
_RE_NINJA = re.compile(rb"^\[(\d+)/(\d+)\]")  # ninja "[n/m] ..."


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
            fail(f"Windows Security blocked {Path(str(cmd[0])).name} (a false positive on a freshly built program). "
                 "Allow it in Windows Security > Virus & threat protection > Protection history, then press SET UP again.")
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
        fail("wit (Wiimms ISO Tools) is not installed. " + TOOLS_HINT)
    step(f"Extracting {wbfs.name} (1-3 min)")
    tmp = ROOT / "Disc" / "_extract"
    shutil.rmtree(tmp, ignore_errors=True)
    run([WIT, "extract", "--psel", "DATA", "--overwrite", "--progress", wbfs, tmp],
        log=ROOT / "logs" / "build" / "extract.log", phase="extract")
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
        try:
            run([exe, "x", "-y", "-bsp1", f"-o{dest}", archive], log=ROOT / "logs" / "build" / "unpack.log", phase="mod")
        except SystemExit:
            if not IS_WIN and archive.suffix.lower() == ".rar":
                print("ERROR: could not unpack the .rar: Linux 7-Zip needs its RAR plugin. "
                      "Run: sudo apt-get install 7zip-rar (Ubuntu: multiverse), or extract the download yourself "
                      "and pick the extracted folder.", flush=True)
            raise
    elif archive.suffix.lower() == ".zip":
        import zipfile
        with zipfile.ZipFile(archive) as z:
            z.extractall(dest)
    else:
        fail(f"cannot unpack {archive.suffix} without 7-Zip " +
             ("(external/7zip/7z.exe is missing)" if IS_WIN else "(install the 7zip package)"))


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

def find_toolchain(game="brawl"):
    """Environment with MSVC (vcvars64) + clang-cl + cmake + ninja on PATH (Linux: clang + cmake + ninja)."""
    if not IS_WIN:
        return find_toolchain_linux(need_7z=game != "brawl")
    vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if not vswhere.exists():
        fail("Visual Studio Build Tools are not installed. " + TOOLS_HINT)
    vs = subprocess.run([str(vswhere), "-latest", "-products", "*", "-requires",
                         "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "Microsoft.VisualStudio.Component.VC.CMake.Project",
                         "-property", "installationPath"],
                        capture_output=True, text=True, creationflags=NO_WINDOW).stdout.strip().splitlines()
    if not vs:
        fail("Visual Studio Build Tools are missing the C++ tools or CMake. " + TOOLS_HINT)
    vcvars = Path(vs[0]) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    # stdin=DEVNULL: the launcher starts us without a console or stdin, and vcvars' cmd chain needs one.
    r = subprocess.run(f'cmd /s /c ""{vcvars}" && set"', capture_output=True, text=True, shell=True,
                       stdin=subprocess.DEVNULL, creationflags=NO_WINDOW)
    out = r.stdout
    if "VCToolsInstallDir=" not in out:
        print(out[-2000:] + r.stderr[-2000:], flush=True)
        fail("vcvars64.bat did not set up the C++ tools. " + TOOLS_HINT)
    env = {k.upper(): v for k, v in os.environ.items()}
    for line in out.splitlines():
        k, sep, v = line.partition("=")
        if sep and k:
            env[k.upper()] = v  # Windows names are case-insensitive: cmd prints "Path", os.environ has "PATH"
    llvm = [Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "LLVM" / "bin",
            Path(vs[0]) / "VC" / "Tools" / "Llvm" / "x64" / "bin"]
    for d in llvm:
        if (d / "clang-cl.exe").exists():
            env["PATH"] = str(d) + os.pathsep + env["PATH"]
            break
    else:
        fail("clang-cl (LLVM) not found. " + TOOLS_HINT)
    for tool in ("cmake", "ninja"):
        if not shutil.which(tool, path=env["PATH"]):
            fail(f"{tool} not found. " + TOOLS_HINT)
    return env


def find_toolchain_linux(need_7z=False):
    """clang/clang++ + cmake + ninja from PATH, wit, 7-Zip (mods), the prebuilt Aurora libs
    (external/aurora/build_linux) and the system headers. Runs before the disc extract and reports everything
    missing at once (forge #6)."""
    os_release = Path("/etc/os-release").read_text(errors="ignore") if Path("/etc/os-release").exists() else ""
    hint = TOOLS_HINT
    if Path("/run/ostree-booted").exists():
        # rpm-ostree/bootc host (forge #9, Bazzite). Inside a Distrobox /run is the box's own, so this stays quiet there.
        hint = DISTROBOX_HINT
    elif "ID=steamos" in os_release:
        # SteamOS: read-only system without compiler or headers (forge #6). A SteamOS update removes the packages
        # again; the built game only needs base libraries (libc, libstdc++, libm, libz) and keeps working.
        # glibc/linux-api-headers show as installed but SteamOS strips /usr/include: reinstall them without --needed.
        hint = ("SteamOS ships without build tools. In Desktop Mode open Konsole and run: sudo steamos-readonly disable; "
                "sudo pacman-key --init; sudo pacman-key --populate archlinux holo; "
                "sudo pacman -S --needed gcc clang cmake ninja; sudo pacman -S glibc linux-api-headers; "
                "sudo steamos-readonly enable. "
                "Then press the button again. A SteamOS update removes these packages: the game you built keeps "
                "working, only setting up a new version needs them again.")
    missing = [t for t in ("clang", "clang++", "cmake", "ninja") if not shutil.which(t)]
    if not WIT:
        missing.append("wit")
    if need_7z and not (shutil.which("7z") or shutil.which("7zz")):
        missing.append("7z")
    if missing:
        fail(f"{', '.join(missing)} not found. " + hint)
    if not (ROOT / "external" / "aurora" / "build_linux" / "libaurora_core.a").exists():
        fail("The graphics library (external/aurora/build_linux) is missing. Dev tree: sh tools/build_linux.sh; "
             "release: download Project Nexus for Linux again.")
    # Compiler present but system headers missing (SteamOS: ninja died on 'linux/limits.h' file not found). Probe
    # once here so the player gets the fix instead of a failed build log.
    probe = subprocess.run(["clang++", "-std=gnu++20", "-fsyntax-only", "-x", "c++", "-"],
                           input="#include <climits>\n#include <cstdio>\n#include <string>\n#include <sys/mman.h>\n",
                           capture_output=True, text=True)
    if probe.returncode != 0:
        err = next((l for l in probe.stderr.splitlines() if "error" in l), probe.stderr.strip()[:200])
        fail(f"The C++ compiler cannot find the system headers ({err.strip()}). " + hint)
    env = dict(os.environ)
    env["CC"], env["CXX"] = "clang", "clang++"
    return env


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


def cmake_build(src, build, extra, env, jobs, target, log, phase):
    # CMCLDEPS_RC=0: some cmake installs ship no cmcldeps.exe; the RC rule then runs "RC <args>" = rc.exe RC1107.
    cc = ["-DCMAKE_C_COMPILER=clang-cl", "-DCMAKE_CXX_COMPILER=clang-cl", "-DCMAKE_NINJA_CMCLDEPS_RC=0"] if IS_WIN \
        else ["-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++"]
    # Install folder moved (forge #6): cmake refuses a cache made in another directory. Drop only the cache, never
    # the folder (runtime/build_linux also holds the prebuilt launcher); ninja then rebuilds everything.
    cache = Path(build) / "CMakeCache.txt"
    if cache.exists():
        made_in = next((l.split("=", 1)[1].strip() for l in cache.read_text(errors="ignore").splitlines()
                        if l.startswith("CMAKE_CACHEFILE_DIR:")), "")
        if made_in and Path(made_in).resolve() != Path(build).resolve():
            print(f"Install folder moved (build cache from {made_in}): configuring again", flush=True)
            cache.unlink()
            shutil.rmtree(Path(build) / "CMakeFiles", ignore_errors=True)
    run(["cmake", "-S", src, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", *cc, *extra],
        env=env, log=log)
    run(["cmake", "--build", build, "--config", "Release", "--target", target, "--", f"-j{jobs}"], env=env,
        log=log.with_suffix(".build.log"), phase=phase)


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
    # Tools first: a missing tool fails in seconds with the full list, not after the 1-3 min disc extract.
    step("Finding build tools")
    env = find_toolchain(game)
    extract_disc(wbfs)
    if game != "brawl":
        install_mod(game, mod)
    jobs = jobs or default_jobs()
    # Always (incremental: seconds when nothing changed; an update may bring a new recompiler).
    # Installs ship one prebuilt recompiler (recomp/build/PREBUILT): the same file on every PC, so a
    # Defender false positive can be cleared once with Microsoft. Dev trees (no marker) rebuild it.
    if not ((RECOMP_BUILD / "PREBUILT").exists() and RECOMP_EXE.exists()):
        step("Building the recompiler (1-2 min the first time)")
        cmake_build(ROOT / "recomp", RECOMP_BUILD, [], env, jobs, "XenonRecomp", logs / "recomp.log",
                    "recompiler")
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
        run([RECOMP_EXE, ROOT / "config" / cfg, ROOT / "recomp/XenonUtils/ppc_context.h"], log=logs / f"recomp_{game}.log",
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
    step(f"Compiling (10-40 min, {jobs} jobs; the PC will be busy)")
    cmake_build(ROOT / "runtime", ROOT / "runtime" / g["build"], g["cmake"], env, jobs, "projectm",
                logs / f"runtime_{game}.log", "compile")
    exe = ROOT / "runtime" / g["build"] / GAME_EXE
    if not exe.exists():
        fail(f"build finished without {GAME_EXE}")
    (exe.parent / "nexus_version.txt").write_text(app_version() + chr(10))  # launcher: rebuild after an update
    step(f"Done: {g['name']} is ready")


def app_version():
    v = ROOT / "VERSION"
    return v.read_text().strip() if v.exists() else "dev"


def check():
    print(f"brawl disc: {'ok' if disc_ok() else 'missing'}")
    for k in ("pplus", "rex"):
        print(f"{k} files: {'ok' if mod_ok(k) else 'missing'}")
    for k, g in GAMES.items():
        print(f"{k} build: {'ok' if (ROOT / 'runtime' / g['build'] / GAME_EXE).exists() else 'missing'}")


def make_manifest(game):
    sd = ROOT / GAMES[game]["sd"]
    lines = [f"{sha1(sd / p)} {p}" for p in mod_manifest_files(game)]
    RECORDS.mkdir(exist_ok=True)
    (RECORDS / f"{game}_files.sha1").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"{len(lines)} files -> records/{game}_files.sha1")


def main():
    a = sys.argv[1:]

    def opt(name):
        return a[a.index(name) + 1] if name in a else None
    if "--check" in a:
        return check()
    if "--make-manifest" in a:
        return make_manifest(opt("--make-manifest"))
    game = opt("--game")
    if game not in GAMES:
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
    build(game, opt("--wbfs"), opt("--mod"), int(opt("--jobs") or 0))


if __name__ == "__main__":
    main()
