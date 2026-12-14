#!/bin/sh
# Plays a running game started with AC_INPUT_LIVE=build/live/in.txt AC_SHOTS=... AC_SHOTS_DIR=${SHOTS:-build/live/shots}:
#   tools/play.sh <seconds to wait> "<ticks from now> <button|LSTICK x y> [hold]" ...
# appends the lines, waits, and prints the newest picture's path.
cd "$(dirname "$0")/.." || exit 1
t=$1; shift
for l in "$@"; do printf '%s\n' "$l" >> build/live/in.txt; done
sleep "$t"
ls ${SHOTS:-build/live/shots}/*.png | tail -1
