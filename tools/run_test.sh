#!/bin/sh
# tools/run_test.sh <name> <seconds> <script> [AC_X=value ...]: a windowed run with the given settings; pictures from
# AC_SHOTS go to build/shots/<name>, the log to build/logs/<name>.log. The player's tacticbunnies.ini and saves are not changed:
# the run plays on a copy, build/profile-test.
cd "$(dirname "$0")/.." || exit 1
n=$1 s=$2 i=$3; shift 3
mkdir -p build/shots/$n
[ -d build/profile-test ] || cp -r build/profile-mrkb build/profile-test
env AC_PROFILE_DIR="$(pwd -W)/build/profile-test" AC_FPS=60 AC_FPS_UNLOCK=off AC_UPSCALING=off AC_FRAME_GENERATION=off AC_FULLSCREEN=0 AC_WINDOW_SIZE=1280x720 \
    AC_OUTPUT_RES=1920x1080 AC_PERF_OVERLAY=off AC_INPUT_SCRIPT=tools/input/$i.txt AC_SHOTS_DIR=build/shots/$n "$@" \
    sh tools/dev_run.sh $n $((s + 120)) --seconds $s --shot build/shots/$n.png
grep "frametime: exit: \|boot: frames\|fatal\|FATAL" build/logs/$n.log | cut -c1-200
