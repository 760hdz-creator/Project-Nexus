"""Stage the Project Nexus install tree (dist/ProjectNexus) from an ALLOWLIST: our own code + licensed
third-party bits. Nothing from the disc, the mods, or anything built from them may land here.

Usage: python -I tools/package.py [--out dist/ProjectNexus]
Then: iscc installer/nexus.iss  (Inno Setup 6) -> dist/ProjectNexus-Setup-<ver>.exe

Linux: python -I tools/package.py --linux  (from Windows or WSL, after sh tools/build_linux.sh and the launcher
+ recompiler builds in runtime/build_linux, recomp/build_linux) -> dist/ProjectNexus-Linux-<ver>.tar.gz.
wit inside (official static x86_64 build in external/wit; SteamOS/Arch/Fedora have no package). No 7-Zip/Python
inside: the setup uses the distro packages (tools/nexus_build.py APT_PACKAGES).
"""
import fnmatch
import shutil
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
                "tools/rex_cpu_sweep.sh", ".gitignore", "CLAUDE.md", "STATE.md"]
AURORA = ROOT / "external" / "aurora"
AURORA_LIB_SKIP = ["glfw3", "SDL3_test", "aurora_main", "imgui-src/examples"]
# Prebuilt by us; the user PC builds only projectm.exe (+ XenonRecomp).
PREBUILT = ["runtime/build/launcher.exe", "runtime/build/pm_net.exe", "runtime/build/steam_api64.dll",
            "runtime/build/SDL3.dll", "recomp/build/XenonRecomp/XenonRecomp.exe"]
# Anything matching these is game data or built from it: abort if one slips into the tree.
FORBIDDEN = ["*.wbfs", "*.iso", "*.dol", "*.rel", "*.pac", "*.gct", "*.elf", "*.brres", "*.thp", "*.brstm",
             "generated*/*", "Disc/*", "nand/*", "assets/*", "projectm.exe"]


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


# Linux: prebuilt launcher + recompiler (the player's PC builds only projectm).
PREBUILT_LINUX = ["runtime/build_linux/launcher", "runtime/build_linux/pm_net", "runtime/build_linux/libsteam_api.so",
                  "recomp/build_linux/XenonRecomp/XenonRecomp"]
# wit (GPLv2, Wiimms ISO Tools) 3.05a static x86_64 from https://wit.wiimm.de/download/wit-v3.05a-r8638-x86_64.tar.gz
# (sha256 df95a14f...8933f). nexus_build.py prefers it over a wit on PATH.
WIT_LINUX = "external/wit/wit-v3.05a-r8638-x86_64"
LINUX_START = """#!/bin/sh
# Project Nexus launcher (Linux). Needs: clang g++ cmake ninja-build python3 7zip 7zip-rar (see README).
cd "$(dirname "$(readlink -f "$0")")" && exec ./runtime/build_linux/launcher "$@"
"""


def package_linux(out):
    n = stage_common(out)
    # Aurora (MIT) prebuilt for Linux: headers, static libs (Dawn, SDL3, imgui, ...), SDL3 + imgui headers, licenses.
    shutil.copytree(AURORA / "include", out / "external/aurora/include")
    for f in (p for p in AURORA.glob("LICENSE*") if p.is_file()):
        copy(f, out / "external/aurora" / f.name)
    b = AURORA / "build_linux"
    for lib in b.rglob("*.a"):
        r = lib.relative_to(b).as_posix()
        if "CMakeFiles" not in r and not any(s in r for s in AURORA_LIB_SKIP):
            copy(lib, out / "external/aurora/build_linux" / r)
    shutil.copytree(b / "_deps/sdl-src/include", out / "external/aurora/build_linux/_deps/sdl-src/include")
    for h in (b / "_deps/imgui-src").glob("*.h"):
        copy(h, out / "external/aurora/build_linux/_deps/imgui-src" / h.name)
    for lic in (p for p in b.glob("_deps/*-src/LICENSE*") if p.is_file()):
        copy(lic, out / "licenses" / f"{lic.parent.name.removesuffix('-src')}-{lic.name}")
    for p in PREBUILT_LINUX:
        copy(ROOT / p, out / p)
    for p in ("bin/wit", "gpl-2.0.txt"):
        copy(ROOT / WIT_LINUX / p, out / WIT_LINUX / p)
    (out / "external/wit/SOURCE.txt").write_text("wit 3.05a by Wiimm, GPLv2. Source: https://wit.wiimm.de/download.html\n")
    (out / "recomp/build_linux/PREBUILT").write_text("XenonRecomp ships prebuilt (tools/nexus_build.py does not rebuild it)\n")
    (out / "ProjectNexus.sh").write_text(LINUX_START, newline="\n")
    check_forbidden(out, ["projectm"])
    # tar.gz with Unix modes (works from Windows too): executables 755, the rest 644; top folder ProjectNexus/.
    ver = (ROOT / "VERSION").read_text().strip() if (ROOT / "VERSION").exists() else "dev"
    tgz = out.parent / f"ProjectNexus-Linux-{ver}.tar.gz"
    exe = {*PREBUILT_LINUX, "ProjectNexus.sh", WIT_LINUX + "/bin/wit"}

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
    # Aurora (MIT) prebuilt: headers, static libs, runtime DLLs, licenses.
    shutil.copytree(AURORA / "include", out / "external/aurora/include")
    for f in (p for p in AURORA.glob("LICENSE*") if p.is_file()):
        copy(f, out / "external/aurora" / f.name)
    b = AURORA / "build"
    for lib in b.rglob("*.lib"):
        r = lib.relative_to(b).as_posix()
        if not any(s in r for s in AURORA_LIB_SKIP):
            copy(lib, out / "external/aurora/build" / r)
    for d in ["_deps/sdl3_prebuilt-src/include"]:
        shutil.copytree(b / d, out / "external/aurora/build" / d)
    for h in (b / "_deps/imgui-src").glob("*.h"):
        copy(h, out / "external/aurora/build/_deps/imgui-src" / h.name)
    for dll in [*(b / "_deps/dawn_prebuilt-src/bin").glob("*.dll"), b / "_deps/sdl3_prebuilt-src/bin/SDL3.dll",
                b / "_deps/png-build/libpng16.dll", b / "_deps/zlib-build/zlib1.dll"]:
        copy(dll, out / "external/aurora/build" / dll.relative_to(b))
    for lic in (p for p in b.glob("_deps/*-src/LICENSE*") if p.is_file()):
        copy(lic, out / "licenses" / f"{lic.parent.name.removesuffix('-src')}-{lic.name}")
    for p in PREBUILT:
        copy(ROOT / p, out / p)
    (out / "recomp/build/PREBUILT").write_text("XenonRecomp.exe ships prebuilt (tools/nexus_build.py does not rebuild it)" + chr(10))
    # Launcher deps before any build exists: Aurora DLLs (zlib1 etc.) + app-local VC++ runtime (VC\Redist,
    # redistributable by Microsoft's license). The game build later copies the same Aurora DLLs here.
    for dll in (out / "external/aurora/build").rglob("*.dll"):
        copy(dll, out / "runtime/build" / dll.name)
    crt = next(Path(r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Redist\MSVC").glob("14.*/x64/Microsoft.VC143.CRT"))
    for dll in ["msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "vcruntime140.dll", "vcruntime140_1.dll"]:
        copy(crt / dll, out / "runtime/build" / dll)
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
    size = sum(p.stat().st_size for p in out.rglob("*") if p.is_file())
    print(f"staged {n} tracked files + third party -> {out} ({size / 2**20:.0f} MB)")


if __name__ == "__main__":
    main()
