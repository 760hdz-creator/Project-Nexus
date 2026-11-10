#!/bin/sh
# Rebuild recompiler, regenerate C++ from assets/brawl.elf, check acceptance.
# Run from repo root: sh tools/regen.sh   (then tools/build_runtime.bat --target projectm)
set -e
cmd //c "tools\build_recomp.bat" > /dev/null
rm -rf generated && mkdir generated
./recomp/build/XenonRecomp/XenonRecomp.exe config/brawl_config.toml recomp/XenonUtils/ppc_context.h > docs/recomp_brawl.log 2>&1
python -I tools/check_recomp_acceptance.py docs/recomp_brawl.log
