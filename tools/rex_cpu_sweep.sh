#!/bin/sh
# REX sweep: one VS match per fighter slot, that slot forced as the CPU (P1 Ness idle, items on as the
# fresh save has them), to find mod-data gaps (missing anims/bones, clone Final assumptions) that only
# show when a CPU uses items or its Final Smash. Guards in hle/pplus_compat.cpp log with PM_ANMCHR_LOG.
# Usage: sh tools/rex_cpu_sweep.sh [slot...]   (default: every BrawlEx SlotConfig id >= 64)
# Env: PM_SWEEP_JOBS (parallel instances, default 4), PM_SWEEP_SECS (per run, default 230).
# No game window by default (PM_NO_GPU=1; set PM_NO_GPU= for a window, placed on the second monitor).
# Output: regress_out/sweep/<slot>.log and a summary line per slot (rc 4 = ran to the watchdog).
cd "$(dirname "$0")/.." || exit 1
OUT=regress_out/sweep
mkdir -p "$OUT"
SLOTS="$*"
if [ -z "$SLOTS" ]; then
    for f in "REX Release 0½ Hotfix 1 - Wii/REX Release 0½ Hotfix 1 - Wii/rex_/pf/BrawlEx/SlotConfig"/Slot*.dat; do
        h=$(basename "$f" .dat | sed 's/Slot//')
        d=$((0x$h))
        [ "$d" -ge 64 ] && SLOTS="$SLOTS $d"
    done
fi
export OUT
export SCRIPT="$(cat tools/regress/rex_vs.script)"
export SECS="${PM_SWEEP_SECS:-230}"
echo $SLOTS | tr ' ' '\n' | xargs -P "${PM_SWEEP_JOBS:-4}" -I{} sh -c '
    log="$OUT/{}.log"
    env PM_NO_GPU="${PM_NO_GPU-1}" PM_MENU_LOCK=1 PM_DISPLAY="${PM_DISPLAY:-secondary}" PM_WATCHDOG="$SECS" PM_NO_AUDIO=1 PM_ANMCHR_LOG=1 PM_FORCE_SLOT=1={},3={} PM_INPUT_SCRIPT="$SCRIPT" \
        runtime/build_rex/projectm.exe > "$log" 2>&1
    rc=$?
    scene=$(grep -a -o "scene scMelee #[0-9]" "$log" | tail -1)
    guards=$(grep -a "^\[anmchr\]" "$log" | sed "s/ (.*//; s/[0-9A-F]\{8\}//g" | sort | uniq -c | tr -s " " | tr "\n" ";")
    crash=$(grep -a -A2 "^\*\*\* host" "$log" | grep -a " in " | head -1 | tr -s " ")
    stall=$(grep -a -c "stalled 2 s" "$log")
    echo "slot {} rc=$rc ${scene:-no-match} stall=$stall ${crash:+CRASH$crash} $guards"
'
