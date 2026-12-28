#!/bin/sh
# Headless regression gate. Each case boots the built runtime with an input script from tools/regress/,
# runs for a fixed wall time (PM_WATCHDOG exits rc 4) and passes when the log reached the expected
# scene with no crash (rc 3), abort (rc 5) or OSPanic. Scripts are scene-relative (see hle/pad.cpp).
# A case that only misses its scene (script timing) is retried once; a crash fails at once.
# Usage: sh tools/regress.sh [case...]   (default: all; ~20 min). Logs: regress_out/<case>.log
# Cases (name, build dir, seconds, expected "[pad] scene" text, extra env):
#   vanilla_match   vanilla VS: CSS -> Mario + CPU -> random stage -> match
#   pplus_vs        P+ full cycle: CSS -> stage -> match -> results -> prize -> CSS #2 -> match #2
#   pplus_training  P+ CSS -> main menu -> Solo -> Training -> CSS -> stage -> match
#   pplus_sse       P+ SSE: new file -> movie -> fight 1 to its end (mash win -> cutscene, or loss -> game
#                   over; the CPU fight outcome varies run to run)
#   rex_vs          REX: title -> main menu -> VS -> CSS (Ness + random CPU, often an EX fighter) -> match #2
#   rex_training    REX: title -> main menu -> Solo -> Training -> CSS (Ness vs preset CPU) -> stage -> match
#   rex_classic     REX: Solo -> Classic -> CSS -> intro -> first match
#   rex_sse         REX: Solo -> Subspace Emissary -> new file -> movie -> fight 1 (to its end, as pplus_sse)
#   rex_allstar     REX: Solo -> All-Star -> CSS (Ness) -> first match
#   rex_events      REX: Solo -> Events -> event 1 -> match to its end -> back to event select
#   rex_stadium     REX: Solo -> Stadium -> Target Smash -> CSS (Ness) -> stage
#   rex_ex_p1       REX: VS with an EX fighter as P1 (Mega Man, CSS row 6) vs CPU forced to Banjo (145) -> match #2
#   rex_ending_ex   REX: Classic CSS -> jump to scEnding as Sol (0xC7, no ending movie: REX CustomEnding stores
#                   `b 0x18` into the scene's movie check) -> A leaves the ending (old build: black, stuck)
cd "$(dirname "$0")/.." || exit 1
OUT="${PM_REGRESS_OUT:-regress_out}"
mkdir -p "$OUT"
fail=0

run() # name build seconds expected [env...]
{
    name=$1 build=$2 secs=$3 want=$4
    # PM_REGRESS_TIME_SCALE=<n> (slow hosts, e.g. WSLg GPU at ~35 fps with frame-locked pads): n x the watchdog.
    secs=$((secs * ${PM_REGRESS_TIME_SCALE:-1}))
    shift 4
    for c in $CASES; do [ "$c" = "$name" ] && break; done
    [ "$c" = "$name" ] || return 0
    log="$OUT/$name.log"
    script=$(cat "tools/regress/$name.script")
    echo "== $name (${secs}s)"
    for attempt in 1 2; do
        # Fresh NAND per run (first boot, no save; the game's file cache nand/tmp copied for load timing).
        nand="$OUT/nand_$name"
        rm -rf "$nand" && mkdir -p "$nand" && { [ -d nand/tmp ] && cp -r nand/tmp "$nand/"; }
        exe="runtime/$build/projectm.exe"
        # PM_REGRESS_LINUX=1 (run inside Linux/WSL): runtime/build_linux[_pplus|_rex]/projectm
        [ -n "$PM_REGRESS_LINUX" ] && exe="runtime/$(echo "$build" | sed 's/^build/build_linux/')/projectm"
        # Frame-locked pads (PM_MENU_LOCK=1): one pad read per game frame, so script read counts do not drift when
        # frames run slower than the 60 Hz pad alarm (Linux/WSLg GPU: stick holds moved the CSS hand less, wrong pick).
        # Game windows open on the second monitor (PM_DISPLAY=secondary; primary if there is only one).
        # Real controllers are hidden: a second one took P2 on the character select, and pplus_vs never got its CPU.
        env SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT=0x0001/0x0001 PM_DISPLAY="${PM_DISPLAY:-secondary}" PM_WATCHDOG="$secs" PM_NO_AUDIO=1 PM_MENU_LOCK=1 PM_NAND_DIR="$nand" PM_INPUT_SCRIPT="$script" "$@" "$exe" > "$log" 2>&1
        rc=$?
        last=$(grep -a '^\[pad\] scene' "$log" | tail -1)
        # "*** " = runtime fatal lines (main.cpp); the game itself prints bare "*****" banners.
        if [ $rc -ne 4 ] || grep -aq 'OSPanic\|OSFatal\|^\*\*\* ' "$log"; then
            echo "   FAIL rc=$rc (crash/abort/panic) last: $last"
            fail=1
            return
        fi
        if grep -aq "^\[pad\] scene $want" "$log"; then
            [ $attempt -eq 1 ] && echo "   ok   last: $last" || echo "   ok (retry) last: $last"
            return
        fi
        # Scene not reached: the input script missed a menu slot (CSS timing varies with async loads); retry once.
        echo "   miss (attempt $attempt) last: $last"
        cp "$log" "$log.$attempt" # kept: the retry overwrites the log
    done
    fail=1
}

CASES="${*:-vanilla_match pplus_vs pplus_training pplus_sse rex_vs rex_training rex_classic rex_sse rex_allstar rex_events rex_stadium rex_ex_p1 rex_ending_ex}"
run vanilla_match build 70 "scMelee" PM_AUTOPRESS=1
run pplus_vs build_pplus 280 "scMelee #2"
run pplus_training build_pplus 100 "scMelee #1"
run pplus_sse build_pplus 340 "\(scAdvVisual #2\|scAdvGameover #1\)"
run rex_vs build_rex 300 "scMelee #2"
run rex_training build_rex 120 "scMelee #1"
run rex_classic build_rex 120 "scMelee #1"
run rex_sse build_rex 300 "\(scAdvVisual #2\|scAdvGameover #1\)"
run rex_allstar build_rex 130 "scMelee #1"
run rex_events build_rex 160 "scSelEvent #2"
run rex_stadium build_rex 130 "scMelee #1"
run rex_ex_p1 build_rex 300 "scMelee #2" PM_FORCE_SLOT=1=145,3=145
run rex_ending_ex build_rex 170 "scMelee #1" PM_SCENE_JUMP=scIntro:scEnding PM_SCENE_JUMP_ARG=0xC7
exit $fail
