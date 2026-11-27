"""Stage the Project Nexus install tree (dist/ProjectNexus) from an ALLOWLIST: our own code + licensed
third-party bits. Nothing from the disc, the mods, or anything built from them may land here.

Usage: python -I tools/package.py [--out dist/ProjectNexus]
Also dist/ProjectNexus-<ver>-Windows-x64.zip: the same tree, for RecompLauncher (docs/recomplauncher.md).
Then: iscc installer/nexus.iss  (Inno Setup 6) -> dist/ProjectNexus-Setup-<ver>.exe

Linux: python -I tools/package.py --linux  (from Windows or WSL, after sh tools/build_linux.sh and the launcher
+ recompiler builds in runtime/build_linux, recomp/build_linux) -> dist/ProjectNexus-Linux-x64-<ver>.tar.gz.
wit, 7-Zip and the prebuilt runtimes inside; the player needs python3 only.
"""
import fnmatch
import shutil
import struct
import os
import subprocess
import sys
import tarfile
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PY_VER = "3.15.0"
PY_URL = f"https://www.python.org/ftp/python/{PY_VER}/python-{PY_VER}-embed-amd64.zip"

# Tracked files that do not ship (dev-only, or pictures of game content).
SKIP_TRACKED = ["docs/screenshots/*", "tools/regress/*", "tools/regress.sh", "tools/net_test.sh",
                "tools/rex_cpu_sweep.sh", "tools/tests_*.py", "docs/next_session.md", ".gitignore", "CLAUDE.md", "STATE.md"]
AURORA = ROOT / "external" / "aurora"
AURORA_LIB_SKIP = ["glfw3", "SDL3_test", "aurora_main", "imgui-src/examples"]
# Prebuilt by us; the player's PC builds only game.dll (tools/game_lib.py).
BUILD_DIRS = ["build", "build_pplus", "build_rex"]  # one runtime per game (PM_PPLUS / PM_REX)
PREBUILT = ["runtime/build/launcher.exe", "runtime/build/pm_net.exe", "runtime/build/steam_api64.dll",
            "runtime/build/SDL3.dll", "recomp/build/XenonRecomp/XenonRecomp.exe",
            *(f"runtime/{d}/projectm.exe" for d in BUILD_DIRS)]
RUNTIME_MAX = 20 << 20  # projectm is our runtime only (~7 MB); with game code linked in it would be ~100 MB
# Anything matching these is game data or built from it: abort if one slips into the tree.
FORBIDDEN = ["*.wbfs", "*.iso", "*.dol", "*.rel", "*.pac", "*.gct", "*.elf", "*.brres", "*.thp", "*.brstm",
             "generated*/*", "Disc/*", "nand/*", "assets/*", "*game.dll", "*game.so", "*game.pdb",
             "*/gameobj/*", "*.o"]


def copy(src, dst):
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)


def stage_common(out):
    """Tracked files + hook records + decomp config: the same on Windows and Linux. Returns the file count."""
    shutil.rmtree(out, ignore_errors=True)
    n = 0
    tracked = subprocess.run(["git", "-C", str(ROOT), "ls-files"], capture_output=True, text=True, check=True).stdout
    for rel in tracked.splitlines():
        if any(fnmatch.fnmatch(rel, p) for p in SKIP_TRACKED):
            continue
        if (ROOT / rel).is_file():
            copy(ROOT / rel, out / rel)
            n += 1
    # Hook records (also tracked; copied here so an uncommitted re-record still ships).
    for p in (ROOT / "records").glob("*"):
        copy(p, out / "records" / p.name)
    # Decomp symbols (CC0): function bounds for prelink + hashes of the supported disc.
    dc = ROOT / "external" / "brawl-decomp"
    shutil.copytree(dc / "config" / "RSBE01_02", out / "external/brawl-decomp/config/RSBE01_02")
    copy(dc / "LICENSE", out / "external/brawl-decomp/LICENSE")
    return n


def check_forbidden(out, extra=()):
    bad = [p for p in out.rglob("*") if p.is_file() and any(
        fnmatch.fnmatch(p.relative_to(out).as_posix(), f) or fnmatch.fnmatch(p.name.lower(), f) for f in [*FORBIDDEN, *extra])]
    if bad:
        sys.exit("FORBIDDEN files staged:\n  " + "\n  ".join(str(p.relative_to(out)) for p in bad[:20]))


# Linux: prebuilt runtimes, launcher + recompiler (the player's PC builds only game.so).
PREBUILT_LINUX = [*(f"runtime/{d.replace('build', 'build_linux')}/projectm" for d in BUILD_DIRS),
                  "runtime/build_linux/launcher", "runtime/build_linux/pm_net", "runtime/build_linux/libsteam_api.so",
                  "recomp/build_linux/XenonRecomp/XenonRecomp"]
# wit (GPLv2, Wiimms ISO Tools) 3.05a static x86_64 from https://wit.wiimm.de/download/wit-v3.05a-r8638-x86_64.tar.gz
# (sha256 df95a14f...8933f). nexus_build.py prefers it over a wit on PATH.
WIT_LINUX = "external/wit/wit-v3.05a-r8638-x86_64"
# 7zz (LGPL + unRAR license) 25.01 static x86_64 from https://www.7-zip.org/a/7z2501-linux-x64.tar.xz
SEVENZIP_LINUX = "external/7zip-linux"
LINUX_START = """#!/bin/sh
# Project Nexus launcher (Linux). Needs python3 (see README).
cd "$(dirname "$(readlink -f "$0")")" && exec ./runtime/build_linux/launcher "$@"
"""


def pe_imports(path):
    """DLL names a Windows program needs (imports + delay imports)."""
    b = path.read_bytes()
    if b[:2] != b"MZ":
        return []
    pe = struct.unpack_from("<I", b, 60)[0]
    sections, opt = struct.unpack_from("<H", b, pe + 6)[0], struct.unpack_from("<H", b, pe + 20)[0]
    dirs = pe + 24 + (112 if struct.unpack_from("<H", b, pe + 24)[0] == 0x20B else 96)
    table = [struct.unpack_from("<IIII", b, pe + 24 + opt + i * 40 + 8) for i in range(sections)]

    def off(rva):
        return next(rva - va + raw for vsize, va, rsize, raw in table if va <= rva < va + max(vsize, rsize))
    out = []
    for index, size, name in ((1, 20, 12), (13, 32, 4)):
        rva = struct.unpack_from("<I", b, dirs + index * 8)[0]
        o = off(rva) if rva else 0
        while o and (n := struct.unpack_from("<I", b, o + name)[0]):
            s = off(n)
            out.append(b[s:b.index(b"\0", s)].decode().lower())
            o += size
    return out


def check_dlls(out):
    """A clean PC has no VC++ runtime: every DLL a program needs lies next to it or belongs to Windows."""
    bad = []
    for p in out.rglob("*"):
        if p.suffix.lower() in (".exe", ".dll", ".pyd"):
            here = {x.name.lower() for x in p.parent.iterdir()}
            bad += [f"{p.relative_to(out)} needs {n}" for n in pe_imports(p) if n not in here and not n.startswith(("api-ms-", "ext-ms-"))
                    and ("140" in n or not (Path(r"C:\Windows\System32") / n).exists())]
    if bad:
        sys.exit("missing DLLs:\n  " + "\n  ".join(bad))


def strip_runtimes(out):
    """Linux projectm without debug info (symbol names stay: crash reports), and proof that it holds no game code."""
    # Windows: the .exe (toolchain/ also holds the Ubuntu llvm-mingw, whose llvm-strip is a symlink Windows cannot run)
    strip = next((ROOT / "toolchain").glob("llvm-mingw-*/bin/llvm-strip" + (".exe" if os.name == "nt" else "")), None) or shutil.which("llvm-strip") or shutil.which("strip")
    for d in BUILD_DIRS:
        exe = out / "runtime" / d.replace("build", "build_linux") / "projectm"
        subprocess.run([str(strip), "--strip-debug", str(exe)], check=True)
        if b"PmGameInit" not in exe.read_bytes() or b"__imp__sub_" in exe.read_bytes():
            sys.exit(f"{exe} holds game code or is not the split runtime: rebuild it (tools/build_linux.sh)")


def package_linux(out):
    n = stage_common(out)
    # Aurora (MIT; Dawn, SDL3, imgui, ...) is inside projectm: only its licenses ship.
    for f in (p for p in AURORA.glob("LICENSE*") if p.is_file()):
        copy(f, out / "licenses" / f"aurora-{f.name}")
    b = AURORA / "build_linux"
    for lic in (p for p in b.glob("_deps/*-src/LICENSE*") if p.is_file()):
        copy(lic, out / "licenses" / f"{lic.parent.name.removesuffix('-src')}-{lic.name}")
    for p in PREBUILT_LINUX:
        copy(ROOT / p, out / p)
    for p in ("bin/wit", "gpl-2.0.txt"):
        copy(ROOT / WIT_LINUX / p, out / WIT_LINUX / p)
    (out / "external/wit/SOURCE.txt").write_text("wit 3.05a by Wiimm, GPLv2. Source: https://wit.wiimm.de/download.html\n")
    for p in ("7zz", "License.txt"):
        copy(ROOT / SEVENZIP_LINUX / p, out / SEVENZIP_LINUX / p)
    copy(ROOT / "runtime/game/linux_prelude.h", out / "runtime/game/linux_prelude.h")  # tools/gen_linux_prelude.sh
    strip_runtimes(out)
    (out / "recomp/build_linux/PREBUILT").write_text("XenonRecomp ships prebuilt (tools/nexus_build.py does not rebuild it)\n")
    (out / "ProjectNexus.sh").write_text(LINUX_START, newline="\n")
    check_forbidden(out)
    # tar.gz with Unix modes (works from Windows too): executables 755, the rest 644; top folder ProjectNexus/.
    ver = (ROOT / "VERSION").read_text().strip() if (ROOT / "VERSION").exists() else "dev"
    tgz = out.parent / f"ProjectNexus-Linux-x64-{ver}.tar.gz"  # the launchers look for the ProjectNexus-Linux prefix
    exe = {*PREBUILT_LINUX, "ProjectNexus.sh", WIT_LINUX + "/bin/wit", SEVENZIP_LINUX + "/7zz"}

    def mode(ti):
        rel = ti.name.split("/", 1)[1] if "/" in ti.name else ""
        ti.uid = ti.gid = 0
        ti.uname = ti.gname = ""
        if ti.isdir():
            ti.mode = 0o755
        else:
            ti.mode = 0o755 if rel in exe or rel.endswith((".sh", ".py")) else 0o644
        return ti
    with tarfile.open(tgz, "w:gz", compresslevel=6) as t:
        t.add(out, arcname="ProjectNexus", filter=mode)
    print(f"staged {n} tracked files + Aurora -> {tgz} ({tgz.stat().st_size / 2**20:.0f} MB)")


def main():
    a = sys.argv[1:]
    if "--linux" in a:
        return package_linux(ROOT / (a[a.index("--out") + 1] if "--out" in a else "dist/ProjectNexus-linux"))
    out = ROOT / (a[a.index("--out") + 1] if "--out" in a else "dist/ProjectNexus")
    n = stage_common(out)
    # wit (GPLv2, Wiimms ISO Tools): binary + cygwin DLLs; source at https://wit.wiimm.de/
    wit = ROOT / "external" / "wit" / "wit-v3.05a-r8638-cygwin64"
    shutil.copytree(wit, out / "external/wit/wit-v3.05a-r8638-cygwin64")
    (out / "external/wit/SOURCE.txt").write_text("wit 3.05a by Wiimm, GPLv2. Source: https://wit.wiimm.de/download.html\n")
    # 7-Zip 25.01 (LGPL + unRAR license: extraction only): unpacks Project+/REX downloads (.zip/.rar/.7z).
    shutil.copytree(ROOT / "external" / "7zip", out / "external/7zip")
    copy(ROOT / "external" / "7zip" / "License.txt", out / "licenses" / "7zip-License.txt")
    # Aurora (MIT; Dawn, SDL3, ...) is inside projectm: its licenses, and its DLLs next to each projectm below.
    for f in (p for p in AURORA.glob("LICENSE*") if p.is_file()):
        copy(f, out / "licenses" / f"aurora-{f.name}")
    b = AURORA / "build"
    aurora_dlls = [*(b / "_deps/dawn_prebuilt-src/bin").glob("*.dll"), b / "_deps/sdl3_prebuilt-src/bin/SDL3.dll",
                   b / "_deps/png-build/libpng16.dll", b / "_deps/zlib-build/zlib1.dll"]
    for lic in (p for p in b.glob("_deps/*-src/LICENSE*") if p.is_file()):
        copy(lic, out / "licenses" / f"{lic.parent.name.removesuffix('-src')}-{lic.name}")
    for p in PREBUILT:
        copy(ROOT / p, out / p)
    (out / "recomp/build/PREBUILT").write_text("XenonRecomp.exe ships prebuilt (tools/nexus_build.py does not rebuild it)" + chr(10))
    for d in BUILD_DIRS:
        exe = out / "runtime" / d / "projectm.exe"
        if exe.stat().st_size > RUNTIME_MAX:
            sys.exit(f"{exe} is {exe.stat().st_size >> 20} MB: it must hold no game code (rebuild the runtime)")
    # Next to each projectm (and the launcher): Aurora's DLLs + app-local VC++ runtime (VC/Redist, redistributable by
    # Microsoft's license; no admin install).
    crt = next(Path(r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Redist\MSVC").glob("14.*/x64/Microsoft.VC143.CRT"))
    for d in BUILD_DIRS:
        for dll in [*aurora_dlls, *(crt / n for n in ["msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "msvcp140_atomic_wait.dll",
                                                      "vcruntime140.dll",
                                                      "vcruntime140_1.dll"])]:
            copy(dll, out / "runtime" / d / dll.name)
    # Embedded Python for the build scripts; ._pth adds ../tools so sibling imports work.
    cache = ROOT / "dist" / "_cache" / Path(PY_URL).name
    if not cache.exists():
        cache.parent.mkdir(parents=True, exist_ok=True)
        print("downloading " + PY_URL)
        urllib.request.urlretrieve(PY_URL, cache)
    with zipfile.ZipFile(cache) as z:
        z.extractall(out / "python")
    pth = next((out / "python").glob("python*._pth"))
    pth.write_text(pth.read_text() + "../tools\n")
    # Safety net.
    check_forbidden(out)
    check_dlls(out)
    ver = (ROOT / "VERSION").read_text().strip()
    zname = out.parent / f"ProjectNexus-{ver}-Windows-x64.zip"
    with zipfile.ZipFile(zname, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for p in sorted(out.rglob("*")):
            if p.is_file():
                z.write(p, p.relative_to(out).as_posix())
    print(f"-> {zname} ({zname.stat().st_size / 2**20:.0f} MB)")
    size = sum(p.stat().st_size for p in out.rglob("*") if p.is_file())
    print(f"staged {n} tracked files + third party -> {out} ({size / 2**20:.0f} MB)")


if __name__ == "__main__":
    main()
