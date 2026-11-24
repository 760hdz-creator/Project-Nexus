"""Compile the recompiled game code (generated*/) into the game library (game.dll / game.so) that the prebuilt runtime
loads (runtime/src/game_abi.h). Needs only a portable compiler: no Visual Studio, no Windows SDK, no admin rights.

Both systems use llvm-mingw (clang + lld) from github.com/mstorsjo/llvm-mingw, pinned by SHA-256, unpacked to
<root>/toolchain (or PM_TOOLCHAIN_DIR). Linux: its clang targets Linux, needs no system headers or libraries (one
pre-expanded header, runtime/game/linux_prelude.h from tools/gen_linux_prelude.sh) and links nothing: libc and libm
come from projectm at load. Used by tools/nexus_build.py; dev box: python -I tools/game_lib.py <game>
"""
import concurrent.futures
import errno
import hashlib
import http.client
import os
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
IS_WIN = os.name == "nt"
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)  # never flash a console window
LIB = "game.dll" if IS_WIN else "game.so"

LLVM_MINGW_VER = "20261104"
LLVM_MINGW_DIR = f"llvm-mingw-{LLVM_MINGW_VER}-ucrt-" + ("x86_64" if IS_WIN else "ubuntu-22.04-x86_64")
LLVM_MINGW_FILE = LLVM_MINGW_DIR + (".zip" if IS_WIN else ".tar.xz")
LLVM_MINGW_URL = f"https://github.com/mstorsjo/llvm-mingw/releases/download/{LLVM_MINGW_VER}/{LLVM_MINGW_FILE}"
LLVM_MINGW_SHA = "552191b5754c49a5a20723276a6fc56541ea1922c4c50b7b669022333fc1b40f" if IS_WIN else \
    "919380403de87dca3c581c2053230cd298af5e891286628ba0613b7fed370926"
LLVM_MINGW_MB = 190 if IS_WIN else 80
# Parts of the download an x64 build does not need (other-architecture runtimes, the debugger).
SKIP = re.compile(r"/(aarch64|arm64ec|armv7|i686)-w64-mingw32/|/bin/(aarch64|arm64ec|armv7|i686)-|lldb|/python/")

# Same code generation choices as the runtime: strict floating point (online play needs identical results), portable
# baseline (no -march). gcodeview + line tables: crash reports name the recompiled function and its PPC line.
FLAGS = ["-std=c++20", "-O2", "-DNDEBUG", "-fno-strict-aliasing", "-ffp-model=strict", "-fno-threadsafe-statics",
         "-DPPC_GUEST_TIMEBASE", "-w"]
LINUX_TARGET = "--target=x86_64-unknown-linux-gnu"
PRELUDE = ROOT / "runtime/game/linux_prelude.h"
# Headers ppc_context.h includes: all inside the prelude on Linux (empty files stand in for them).
STD_HEADERS = ["algorithm", "climits", "cmath", "csetjmp", "cstdint", "cstdlib", "cstring", "cstddef", "x86/avx.h", "x86/sse.h",
               "x86/sse4.1.h"]
if IS_WIN:
    FLAGS += ["-gcodeview", "-gline-tables-only"]
    LINK = ["-shared", "-static", "-Wl,--exclude-all-symbols", "-Wl,--pdb="]
else:
    # -Bsymbolic + default visibility: calls stay inside the library, and crash reports can name its functions.
    FLAGS += [LINUX_TARGET, "-fPIC", "-fno-semantic-interposition", "-g1", "-Wno-invalid-constexpr", "-nostdinc", "-nostdinc++"]
    LINK = [LINUX_TARGET, "-shared", "-nostdlib", "-fuse-ld=lld", "-Wl,-Bsymbolic"]


class BuildError(Exception):
    pass


def toolchain_dir():
    return Path(os.environ.get("PM_TOOLCHAIN_DIR") or ROOT / "toolchain")


def _download(url, dst, want, report):
    tmp = dst.with_name(dst.name + ".part")
    h = hashlib.sha256()
    try:
        with urllib.request.urlopen(url, timeout=60) as r, open(tmp, "wb") as f:
            total, got = int(r.headers.get("Content-Length") or 0), 0
            while chunk := r.read(1 << 20):
                f.write(chunk)
                h.update(chunk)
                got += len(chunk)
                if total:
                    report(got / total)
    except (OSError, http.client.HTTPException) as e:
        tmp.unlink(missing_ok=True)
        if getattr(e, "errno", 0) == errno.ENOSPC:
            raise  # nexus_build.main: the disk is full
        raise BuildError(f"could not download the compiler ({e}). Check the internet connection and press the button again.")
    if h.hexdigest() != want:
        tmp.unlink()
        raise BuildError("the downloaded compiler does not match its checksum. Press the button again.")
    os.replace(tmp, dst)


def compiler(step=print, report=lambda f: None):
    """Path of clang++ (fetched on first use)."""
    exe = "clang++.exe" if IS_WIN else "clang++"
    d = toolchain_dir() / LLVM_MINGW_DIR
    # The program itself too: antivirus can remove it after the unpack.
    if not (d / "bin" / exe).exists() or not ((d / "ok").exists() or os.environ.get("PM_TOOLCHAIN_DIR")):
        d.parent.mkdir(parents=True, exist_ok=True)
        z = d.with_name(LLVM_MINGW_FILE)
        step(f"Downloading the compiler (LLVM-MinGW, about {LLVM_MINGW_MB} MB, only once)")
        _download(LLVM_MINGW_URL, z, LLVM_MINGW_SHA, report)
        step("Unpacking the compiler")
        shutil.rmtree(d, ignore_errors=True)
        if IS_WIN:
            with zipfile.ZipFile(z) as f:
                f.extractall(d.parent, [n for n in f.namelist() if not SKIP.search(n)])
        else:
            with tarfile.open(z) as f:
                f.extractall(d.parent, [m for m in f.getmembers() if not SKIP.search(m.name)])
        z.unlink()
        (d / "ok").write_text("unpacked\n")
    return d / "bin" / exe


def _run(cmd):
    r = subprocess.run([str(c) for c in cmd], cwd=ROOT, capture_output=True, text=True, errors="replace",
                       stdin=subprocess.DEVNULL, creationflags=NO_WINDOW)
    return r.returncode, r.stdout + r.stderr


def build(game, gen, out_dir, jobs, log, step=print, report=lambda f: None, dl_report=lambda f: None):
    """generated code in `gen` -> out_dir/game.dll|so. Objects are kept in out_dir/gameobj and reused when nothing that
    goes into them changed. report(0..1) = compile progress."""
    cxx = compiler(step, dl_report)
    obj = out_dir / "gameobj"
    obj.mkdir(parents=True, exist_ok=True)
    hooks = ROOT / "records" / f"hooks_{game}.txt"
    inc = "".join(f"PM_{k}({a})\n" for k, a in (l.split() for l in hooks.read_text().splitlines() if l.strip()))
    if not (obj / "game_hooks.inc").exists() or (obj / "game_hooks.inc").read_text() != inc:
        (obj / "game_hooks.inc").write_text(inc, newline="\n")
    includes = ["-I", gen, "-I", obj]
    headers = [gen / "ppc_config.h", gen / "ppc_context.h", gen / "ppc_recomp_shared.h", ROOT / "runtime/src/game_abi.h"]
    if IS_WIN:
        includes += ["-I", ROOT / "recomp/thirdparty/simde"]
    else:
        for h in STD_HEADERS:
            (obj / "std" / h).parent.mkdir(parents=True, exist_ok=True)
            (obj / "std" / h).write_text("")
        includes += ["-I", obj / "std", "-include", PRELUDE]
        headers.append(PRELUDE)

    # Everything shared by all objects: compiler, flags, headers.
    base = hashlib.sha1()
    for part in (_run([cxx, "--version"])[1], " ".join(FLAGS)):
        base.update(part.encode())
    for h in headers:
        base.update(h.read_bytes())
    main_cpp = ROOT / "runtime/game/game_main.cpp"
    work = []
    sources = sorted(gen.glob("ppc_recomp.*.cpp")) + [gen / "ppc_func_mapping.cpp", main_cpp]
    for src in sources:
        k = base.copy()
        k.update(src.read_bytes())
        if src == main_cpp:
            k.update(inc.encode())
        o = obj / (src.stem + ".o")
        key = o.with_suffix(".key")
        if not (o.exists() and key.exists() and key.read_text() == k.hexdigest()):
            work.append((src, o, key, k.hexdigest()))
    keep = {s.stem for s in sources}
    for f in obj.glob("*.o"):
        if f.stem not in keep:  # a file the recompiler no longer makes
            f.unlink()
    total = sum(s.stat().st_size for s, *_ in work) or 1
    done = 0

    def one(item):
        src, o, key, digest = item
        key.unlink(missing_ok=True)
        rc, text = _run([cxx, *FLAGS, *includes, "-c", src, "-o", o])
        if rc == 0:
            key.write_text(digest)
        return item, rc, text
    with open(log, "w", encoding="utf-8") as lf:
        lf.write(f"{len(work)} of {len(sources)} files to compile, {jobs} jobs, {cxx}\n")
        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            # Largest first: no long file left alone at the end.
            futures = [pool.submit(one, w) for w in sorted(work, key=lambda w: -w[0].stat().st_size)]
            for f in concurrent.futures.as_completed(futures):
                (src, *_), rc, text = f.result()
                if rc:
                    for x in futures:
                        x.cancel()
                    lf.write(f"FAILED ({rc}) {src.name}\n{text}\n")
                    raise BuildError(f"compiling {src.name} failed (log: {log})")
                done += src.stat().st_size
                report(done / total)
        lib = out_dir / LIB
        if work or not lib.exists():
            rsp = obj / "link.rsp"
            rsp.write_text("\n".join(f'"{(obj / (s.stem + ".o")).as_posix()}"' for s in sources) + "\n", encoding="utf-8")
            tmp = obj / LIB
            link = [a + str(obj / "game.pdb") if a.endswith("--pdb=") else a for a in LINK]
            rc, text = _run([cxx, *link, "@" + str(rsp), "-o", tmp])
            lf.write(text)
            if rc:
                raise BuildError(f"linking the game failed (log: {log})")
            os.replace(tmp, lib)  # never a half-written library in place
            if IS_WIN:
                os.replace(obj / "game.pdb", out_dir / "game.pdb")
    return lib


if __name__ == "__main__":
    import time
    GAMES = {"brawl": ("generated", ""), "pplus": ("generated_pplus", "_pplus"), "rex": ("generated_rex", "_rex")}
    for g in sys.argv[1:]:
        gen, suffix = GAMES[g]
        t = time.time()
        out = ROOT / "runtime" / (("build" if IS_WIN else "build_linux") + suffix)
        (ROOT / "logs/build").mkdir(parents=True, exist_ok=True)
        try:
            lib = build(g, ROOT / gen, out, max(1, (os.cpu_count() or 4) - 2), ROOT / "logs/build" / f"game_{g}.log")
        except BuildError as e:
            sys.exit(f"ERROR: {e}")
        print(f"{lib} {lib.stat().st_size >> 20} MB, {time.time() - t:.0f} s")
