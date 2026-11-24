"""Setup failure messages (no game files, no internet needed). Run: python -I tools/tests_setup.py"""
import errno
import importlib.util
import io
import sys
import tempfile
from contextlib import redirect_stdout
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("nexus_build", HERE / "nexus_build.py")
nb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(nb)
gl = nb.game_lib
REAL_DOWNLOAD = gl._download


def error_of(fn):
    try:
        fn()
    except gl.BuildError as e:
        return str(e)
    return ""


def run_main(d, exc):
    """nexus_build.main() with a build that raises exc: (launcher text, exit code)."""
    nb.ROOT = d

    def boom(*a):
        raise exc
    nb.build, sys.argv = boom, ["nexus_build.py", "--game", "brawl"]
    out = io.StringIO()
    code = 0
    with redirect_stdout(out):
        try:
            nb.main()
        except SystemExit as e:
            code = e.code
    return out.getvalue(), code


def no_internet(d):
    e = error_of(lambda: REAL_DOWNLOAD("http://127.0.0.1:1/x", d / "c.zip", "0", lambda f: None))
    assert "internet" in e, e
    assert not list(d.iterdir())


def cut_download(d):
    (d / "src").write_bytes(b"half a compiler")
    e = error_of(lambda: REAL_DOWNLOAD((d / "src").as_uri(), d / "c.zip", "0" * 64, lambda f: None))
    assert "checksum" in e, e
    assert not (d / "c.zip").exists() and not (d / "c.zip.part").exists()


def full_disk_while_downloading_is_not_called_internet(d):
    (d / "src").write_bytes(b"x")

    def full(f):
        raise OSError(errno.ENOSPC, "No space left on device")
    try:
        REAL_DOWNLOAD((d / "src").as_uri(), d / "c.zip", "0", full)
    except gl.BuildError as e:
        assert False, e
    except OSError as e:
        assert e.errno == errno.ENOSPC
    assert not (d / "c.zip.part").exists()


def removed_clang_is_fetched_again(d):
    gl.toolchain_dir = lambda: d
    t = d / gl.LLVM_MINGW_DIR
    t.mkdir()
    (t / "ok").write_text("unpacked\n")

    def fetch(*a):
        raise gl.BuildError("fetched")
    gl._download = fetch
    assert error_of(gl.compiler) == "fetched"


def full_disk_message(d):
    out, code = run_main(d, OSError(errno.ENOSPC, "No space left on device"))
    assert code == 1 and "ERROR: " in out and "disk is full" in out, out


def blocked_program_message(d):
    e = OSError(22, "virus")
    e.winerror = 225
    out, code = run_main(d, e)
    assert code == 1 and "ERROR: " in out and "Windows Security" in out, out


def other_os_error_message(d):
    out, code = run_main(d, PermissionError(13, "Permission denied", "generated"))
    assert code == 1 and "ERROR: " in out and "Permission denied" in out, out


for fn in (no_internet, cut_download, full_disk_while_downloading_is_not_called_internet, removed_clang_is_fetched_again,
           full_disk_message, blocked_program_message, other_os_error_message):
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as t:
        try:
            fn(Path(t))
            print("ok", fn.__name__)
        except Exception as e:
            print("FAIL", fn.__name__, repr(e)[:160])
            fails = True
sys.exit(1 if "fails" in globals() else 0)
