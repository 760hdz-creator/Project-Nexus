#!/bin/sh
# Two-instance rollback session on loopback (docs/design_online.md, phase 2): vanilla, two Marios on Final
# Destination, both reach the match by the same CSS script, then each side plays its own inputs
# (tools/regress/net_host.script / net_join.script). Pass: "[net] frame N in sync" lines and no DESYNC.
# Usage: sh tools/net_test.sh [seconds] [extra env...]   Logs: regress_out/net_host.log, net_join.log
# RELAY=1: through two pm_net relays (game -> pm_net -> TCP 28200 -> pm_net -> game; the joiner game on 28101),
# the path a Steam session takes with the peer link swapped. Relay logs: regress_out/relay_host.log, relay_join.log
# DIRECT=1: through pm_net direct play (netrelay/direct.inl: UDP on loopback 28220, no Steam, STUN and UPnP off), the
# path a join-code session takes; works with PLAYERS=3|4 (one relay per joiner). PM_DIRECT_LAG=<ms> and
# PM_DIRECT_LOSS=<percent> in the environment add lag and packet loss. Logs: regress_out/direct_host.log, direct_join*.log
# BUILD=build_pplus|build_rex: that runtime, scripts tools/regress/net_<pplus|rex>_<host|join>.script (pm_net
# always from runtime/build).
# SPEC=1: a third instance spectates (PM_NET=spectate on the host's port 28110, the joiner's CSS script), started
# SPEC_DELAY seconds after the joiner (default 0), backend SPEC_BACKEND (default null). Log: regress_out/net_spec.log;
# SPEC_NAV=1: the spectator runs without a script (its auto-nav reaches the match). The host log has the
# spectator's checkpoint compares ("spectator 0 frame N in sync").
cd "$(dirname "$0")/.." || exit 1
secs=${1:-110}; [ $# -gt 0 ] && shift
mkdir -p regress_out
base="PM_WATCHDOG=$secs"
# Autopress (A every second until the first script entry) only for vanilla, like regress.sh: on a fresh REX NAND
# its early taps change the boot path and the host never leaves the CSS.
[ -z "$BUILD" ] || [ "$BUILD" = build ] && base="$base PM_AUTOPRESS=1"
[ -z "$AUDIO" ] && base="$base PM_NO_AUDIO=1" # AUDIO=1: sound on (as players have it)
common="PM_FORCE_HUMAN=1 PM_FORCE_STAGE=2 PM_FORCE_SLOT=1=0 $base"
# Fresh NAND per instance, like regress.sh (first boot, no save; nand/tmp file cache copied for load timing): the
# dev save drifts (a REX run saved Rules there and the CSS script then opened Rules), and two instances must not
# write one save file at once.
for r in host join spec j3 j4; do n="regress_out/nand_net_$r"; rm -rf "$n" && mkdir -p "$n" && { [ -d nand/tmp ] && cp -r nand/tmp "$n/"; }; done
# SAVE=1: the host starts with the dev save (nand/autosv*.bin), as a player who has played would; with boot sync
# (PM_NET_BOOTSYNC, default on for PM_NET players) the joiner then boots from the host's save.
[ -n "$SAVE" ] && cp nand/autosv*.bin regress_out/nand_net_host/
# NOFORCE=1: the joiner gets no PM_FORCE_*: its match comes only from the host (session MatchSetup).
jcommon=$common; [ -n "$NOFORCE" ] && jcommon=$base
# CSS=1: shared character select (PM_NET_CSS=1): both sides pick on one CSS (host P1, joiner P2), scripts
# net_<tag>host_css / join_css, no forced picks (they would hide a broken shared CSS).
[ -z "$CSS" ] && CSS=1 # online uses the shared CSS in all builds (CSS=0: old per-side pick path, broken on REX)
[ "$CSS" = 0 ] && CSS=
sfx=; [ -n "$CSS" ] && { common="PM_NET_CSS=1 PM_FORCE_STAGE=2 $base"; jcommon=$common; sfx=_css; }
# MULTI=1: two matches (host quits match 1 from pause, results, CSS #2 keeps picks): scripts *_multi; pass ~500 s.
[ -n "$MULTI" ] && sfx=${sfx}_multi
joinport=28100
build=${BUILD:-build}
tag=${build#build}; tag=${tag#_}; tag=${tag:+${tag}_}
if [ -n "$RELAY" ]; then
    joinport=28101
    runtime/build/pm_net.exe --game-connect 28100 --peer-listen 28200 ${SPEC:+--spec-listen 28210} > regress_out/relay_host.log 2>&1 &
    runtime/build/pm_net.exe --game-listen 28101 --peer-connect 28200 > regress_out/relay_join.log 2>&1 &
    # RELAY=1 SPEC=1: the spectator too goes through its own pm_net (game 28111 -> TCP 28210 -> host pm_net, which
    # opens one connection per spectator to the host game's 28110).
    [ -n "$SPEC" ] && runtime/build/pm_net.exe --game-listen 28111 --peer-connect 28210 --spectate > regress_out/relay_spec.log 2>&1 &
fi
# PLAYERS=3|4: more joiners (P3, P4) on the joiner's CSS script, null backend; logs net_j3.log / net_j4.log.
players=${PLAYERS:-2}
if [ -n "$DIRECT" ]; then
    joinport=28101
    PM_DIRECT_STUN=0 PM_DIRECT_UPNP=0 runtime/build/pm_net.exe --direct-host $players --direct-port 28220 --game-connect 28100 > regress_out/direct_host.log 2>&1 &
    dpids=$!
    sleep 1
    for j in $(seq 2 $players); do
        PM_DIRECT_STUN=0 runtime/build/pm_net.exe --direct-join 127.0.0.1:28220 --game-listen $((28099 + j)) > regress_out/direct_join$j.log 2>&1 &
        dpids="$dpids $!"
        sleep 1 # join order = player order
    done
fi
env $common "$@" PM_NET_PLAYERS=$players PM_NET_DUMP=${NET_DUMP:+regress_out/nd_host} PM_NAND_DIR=regress_out/nand_net_host PM_NET=host PM_INPUT_SCRIPT="$(cat tools/regress/net_${tag}host${sfx}.script)" runtime/$build/projectm.exe > regress_out/net_host.log 2>&1 &
hostpid=$!
sleep ${JOIN_DELAY:-2} # JOIN_DELAY=<s>: the joiner arrives that much later (host waits at its scMelee)
specpid=
if [ -n "$SPEC" ]; then
    # SPEC_NAV=1: no script, no autopress, no forced picks: the spectator's own auto-nav (hle/pad.cpp) walks boot -> scMelee.
    if [ -n "$SPEC_NAV" ]; then scommon="PM_NO_AUDIO=1"; sscript=; else scommon=$jcommon; sscript="$(cat tools/regress/net_${tag}join${sfx}.script)"; fi
    (sleep ${SPEC_DELAY:-0}; env $scommon PM_WATCHDOG=$((secs + ${SPEC_DELAY:-0})) "$@" PM_NAND_DIR=regress_out/nand_net_spec PM_NET=spectate ${RELAY:+PM_NET_SPEC_PORT=28111} PM_GFX_BACKEND=${SPEC_BACKEND:-null} ${sscript:+PM_INPUT_SCRIPT="$sscript"} runtime/$build/projectm.exe > regress_out/net_spec.log 2>&1) &
    specpid=$!
fi
# Extra joiners connect after the main joiner (it stays P2); script net_<tag>join3<sfx>.script if present (another
# character: two hands on one spot kept the CSS from starting).
extra=
for j in $(seq 3 $players); do
    js=tools/regress/net_${tag}join$j${sfx}.script; [ -f "$js" ] || js=tools/regress/net_${tag}join${sfx}.script
    jp=$joinport; [ -n "$DIRECT" ] && jp=$((28099 + j)) # direct play: one relay (and game port) per joiner
    (sleep $((j - 1)); env $jcommon "$@" PM_NET_DUMP=${NET_DUMP:+regress_out/nd_j$j} PM_NAND_DIR=regress_out/nand_net_j$j PM_NET=join PM_NET_PORT=$jp PM_GFX_BACKEND=null PM_INPUT_SCRIPT="$(cat $js)" runtime/$build/projectm.exe > regress_out/net_j$j.log 2>&1) &
    extra="$extra $!"
done
env $jcommon "$@" PM_NET_DUMP=${NET_DUMP:+regress_out/nd_join} PM_NAND_DIR=regress_out/nand_net_join PM_NET=join PM_NET_PORT=$joinport PM_GFX_BACKEND=${JOIN_BACKEND:-vulkan} PM_INPUT_SCRIPT="$(cat tools/regress/net_${tag}join${sfx}.script)" runtime/$build/projectm.exe > regress_out/net_join.log 2>&1
wait $hostpid
for p in $extra; do wait $p; done
[ -n "$specpid" ] && wait $specpid
[ -n "$RELAY" ] && taskkill //F //IM pm_net.exe > /dev/null 2>&1
[ -n "$DIRECT" ] && kill $dpids 2> /dev/null # only our own relays (a player's pm_net may run on this PC)
for s in host join $(for j in $(seq 3 $players); do echo j$j; done) ${SPEC:+spec}; do
    echo "== $s: $(grep -ac '^\[net\] frame [0-9]* in sync' regress_out/net_$s.log) in sync, $(grep -ac DESYNC regress_out/net_$s.log) desync, $(grep -ac "checkpoint differs" regress_out/net_$s.log) single differing"
    grep -a '^\[net\] \(state\|session\)\|^\*\*\* ' regress_out/net_$s.log
    grep -a '^\[net\] frame [0-9]* in sync' regress_out/net_$s.log | tail -1
done
[ -n "$SPEC" ] && echo "== spectator compares on the host: $(grep -ac 'spectator [0-9]* frame [0-9]* in sync' regress_out/net_host.log) in sync, $(grep -ac 'spectator [0-9]* DESYNC' regress_out/net_host.log) desync"
