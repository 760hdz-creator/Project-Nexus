# Extract the REL modules a mod packs into a .pac archive (REX: common2.pac carries its own
# sora_melee) when they differ from the vanilla module of the same ID. Output: <out_dir>/<name>.rel,
# named after the vanilla module, for tools/prelink.py --overlay.
# usage: python -I tools/pac_rels.py <file.pac> <Disc/DATA> <out_dir>
import glob
import os
import struct
import subprocess
import sys
import tempfile

pac, disc, out = sys.argv[1:4]
os.makedirs(out, exist_ok=True)
vanilla = {}
for p in glob.glob(os.path.join(disc, "files", "module", "*.rel")):
    with open(p, "rb") as f:
        vanilla[struct.unpack(">I", f.read(4))[0]] = p

here = os.path.dirname(os.path.abspath(__file__))
listing = subprocess.run([sys.executable, "-I", os.path.join(here, "brawl_arc.py"), pac], check=True, capture_output=True, text=True).stdout
with tempfile.TemporaryDirectory() as tmp:
    for line in listing.splitlines():
        idx, _, _, size, head = line.split()[:5]
        mid = int(head[:8], 16)
        if mid not in vanilla or head[8:16] != "00000000":  # REL: id word, then next/prev links (0)
            continue
        dst = os.path.join(tmp, f"e{idx}.rel")
        subprocess.run([sys.executable, "-I", os.path.join(here, "brawl_arc.py"), pac, idx, dst], check=True, capture_output=True)
        data = open(dst, "rb").read()
        if data != open(vanilla[mid], "rb").read():
            name = os.path.splitext(os.path.basename(vanilla[mid]))[0]
            with open(os.path.join(out, name + ".rel"), "wb") as f:
                f.write(data)
            print(f"{pac}: entry {idx} = modified {name} (id {mid}, {len(data)} bytes)")
