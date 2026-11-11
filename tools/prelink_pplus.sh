#!/bin/sh
# Project+ image: prelink (P+ RELs, fixed OverlayCommon modules at console addresses, Syringe RELs,
# recorded Gecko code patches) + recompile. Run from the repo root.
# Syringe RELs: python -I tools/brawl_arc.py "<P+>/pf/system/common2.pac" 15 Project+.v3.2.1.Wii/extra_rels/sy_core.rel
#               + cp <P+>/pf/plugins/*.rel Project+.v3.2.1.Wii/extra_rels/
set -e
PP="Project+.v3.2.1.Wii/Project+ v3.2.1 (Wii)/Project+"
# common3.pac carries P+'s own sora_menu_name (OverlayCommon modules load from the pacs).
python -I tools/pac_rels.py "$PP/pf/system/common3.pac" Disc/DATA Project+.v3.2.1.Wii/common3_rels
python -I tools/prelink.py Disc/DATA external/brawl-decomp/config/RSBE01_02 assets/pplus.elf \
  --overlay "$PP/pf/module" --overlay Project+.v3.2.1.Wii/common3_rels \
  --extra Project+.v3.2.1.Wii/extra_rels \
  --fixed 27=8070A940:80B84DC0,1=806BB480:80708C40,11=806B08C0:806BB380,18=806A3A60:806B07E0,10=80682800:806A3960,17=80680C40:80682720,16=80673FA0:80680AA0 \
  --gecko assets/pplus.gecko_rec.txt "$PP" \
  --syringe assets/pplus.syringe_rec.txt \
  --split config/pplus_splits.txt
recomp/build/XenonRecomp/XenonRecomp.exe config/pplus_config.toml recomp/XenonUtils/ppc_context.h > docs/recomp_pplus.log 2>&1
grep "Unrecognized" docs/recomp_pplus.log || true
