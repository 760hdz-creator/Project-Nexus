"""Disc setup checks (forge #12). Run: python -I tools/tests_disc.py  (no game files needed; fake disc in a temp dir)"""
import hashlib
import importlib.util
import tempfile
from pathlib import Path

spec = importlib.util.spec_from_file_location("nexus_build", Path(__file__).with_name("nexus_build.py"))
nb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(nb)

GOOD, BAD = b"good dol", b"wrong dol"


def setup(d, content):
    """nexus_build on a temp tree with a one-file disc; wit is faked to write `content`."""
    nb.ROOT, nb.DISC, nb.WRONG_DISC = d, d / "Disc/DATA", d / "Disc/DATA_wrong"
    nb.WIT = "wit"
    nb.disc_entries = lambda: [(Path("sys/main.dol"), hashlib.sha1(GOOD).hexdigest())]

    def fake_run(cmd, **kw):
        assert not nb.IS_WIN or kw["env"]["LC_ALL"] == "en_US.UTF-8"  # paths with accents
        f = Path(cmd[-1]) / "sys/main.dol"
        f.parent.mkdir(parents=True)
        f.write_bytes(content)
    nb.run = fake_run
    img = d / "game.iso"
    img.write_bytes(b"")
    return img


def put(d, content):
    f = d / "Disc/DATA/sys/main.dol"
    f.parent.mkdir(parents=True)
    f.write_bytes(content)


def fails(*a):
    try:
        nb.extract_disc(*a)
    except SystemExit:
        return True
    return False


def case(fn):
    with tempfile.TemporaryDirectory() as t:
        fn(Path(t))
    print("ok", fn.__name__)


def wrong_image_is_not_kept(d):
    assert fails(setup(d, BAD))
    assert not (d / "Disc/DATA").exists() and not (d / "Disc/_extract").exists()


def wrong_image_keeps_old_files(d):
    img = setup(d, BAD)
    put(d, b"older")
    assert fails(img)
    assert (d / "Disc/DATA/sys/main.dol").read_bytes() == b"older"


def stuck_install_gets_picker_again(d):
    setup(d, GOOD)
    put(d, BAD)
    assert fails(None)
    assert not (d / "Disc/DATA").exists()  # launcher HaveDisc() is false: it asks for the image
    assert (d / "Disc/DATA_wrong/sys/main.dol").read_bytes() == BAD


def right_image_after_wrong(d):
    img = setup(d, GOOD)
    put(d, BAD)
    assert fails(None)
    nb.extract_disc(img)
    assert (d / "Disc/DATA/sys/main.dol").read_bytes() == GOOD
    assert not (d / "Disc/DATA_wrong").exists() and not (d / "Disc/_extract").exists()


def good_disc_untouched(d):
    setup(d, BAD)
    put(d, GOOD)
    nb.extract_disc(None)
    assert (d / "Disc/DATA/sys/main.dol").read_bytes() == GOOD


for c in (wrong_image_is_not_kept, wrong_image_keeps_old_files, stuck_install_gets_picker_again,
          right_image_after_wrong, good_disc_untouched):
    case(c)
