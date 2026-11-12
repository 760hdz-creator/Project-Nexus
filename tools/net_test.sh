#!/bin/sh
# Two-instance rollback session on loopback (docs/design_online.md, phase 2): vanilla, two Marios on Final
# Destination, both reach the match by the same CSS script, then each side plays its own inputs
# (tools/regress/net_host.script / net_join.script). Pass: "[net] frame N in sync" lines and no DESYNC.
# Usage: sh tools/net_test.sh [seconds] [extra env...]   Logs: regress_out/net_host.log, net_join.log
cd "$(dirname "$0")/.." || exit 1
secs=${1:-110}; [ $# -gt 0 ] && shift
mkdir -p regress_out
common="PM_FORCE_HUMAN=1 PM_FORCE_STAGE=2 PM_FORCE_SLOT=1=0 PM_WATCHDOG=$secs PM_NO_AUDIO=1 PM_AUTOPRESS=1"
env $common "$@" PM_NET_DUMP=${NET_DUMP:+regress_out/nd_host} PM_NET=host PM_INPUT_SCRIPT="$(cat tools/regress/net_host.script)" runtime/build/projectm.exe > regress_out/net_host.log 2>&1 &
sleep 2
env $common "$@" PM_NET_DUMP=${NET_DUMP:+regress_out/nd_join} PM_NET=join PM_GFX_BACKEND=${JOIN_BACKEND:-vulkan} PM_INPUT_SCRIPT="$(cat tools/regress/net_join.script)" runtime/build/projectm.exe > regress_out/net_join.log 2>&1
wait
for s in host join; do
    echo "== $s: $(grep -ac 'in sync' regress_out/net_$s.log) in sync, $(grep -ac DESYNC regress_out/net_$s.log) desync, $(grep -ac "checkpoint differs" regress_out/net_$s.log) single differing"
    grep -a '^\[net\] \(state\|session\)\|^\*\*\* ' regress_out/net_$s.log
    grep -a 'in sync' regress_out/net_$s.log | tail -1
done
