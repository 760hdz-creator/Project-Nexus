#!/bin/sh
# Super Smash REX image (Project+ based): prelink (REX RELs incl. sy_core.rel from pf/module, fixed
# OverlayCommon modules at console addresses, pf/plugins, recorded Gecko/Syringe patches when present)
# + recompile. Run from the repo root. Records come from runs of the previous build
# (PM_GECKO_RECORD=assets/rex.gecko_rec.txt; PM_RAMDUMP + tools/syringe_rec.py, as for P+).
set -e
SD="REX Release 0½ Hotfix 1 - Wii/REX Release 0½ Hotfix 1 - Wii"
RX="$SD/rex_"
# Modules REX packs into common2.pac that differ from vanilla (its sora_melee) overlay last.
python -I tools/pac_rels.py "$RX/pf/system/common2.pac" Disc/DATA "$SD/common2_rels"
set -- --overlay "$RX/pf/module" --overlay "$SD/common2_rels" --extra "$RX/pf/plugins" \
  --fixed 27=8070A940:80B84DC0,1=806BB480:80708C40,11=806B08C0:806BB380,18=806A3A60:806B07E0,10=80682800:806A3960,17=80680C40:80682720,16=80673FA0:80680AA0
[ -f assets/rex.gecko_rec.txt ] && set -- "$@" --gecko assets/rex.gecko_rec.txt "$RX"
[ -f assets/rex.syringe_rec.txt ] && set -- "$@" --syringe assets/rex.syringe_rec.txt
[ -f config/rex_splits.txt ] && set -- "$@" --split config/rex_splits.txt
python -I tools/prelink.py Disc/DATA external/brawl-decomp/config/RSBE01_02 assets/rex.elf "$@"
[ -f assets/rex.splices.bin ] || printf '\0\0\0\0' > assets/rex.splices.bin
recomp/build/XenonRecomp/XenonRecomp.exe config/rex_config.toml recomp/XenonUtils/ppc_context.h > docs/recomp_rex.log 2>&1
grep "Unrecognized" docs/recomp_rex.log || true
