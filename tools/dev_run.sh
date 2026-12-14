#!/bin/sh
# dev_run.sh <log name> <timeout s> <args...>: run the developer build with its output in build/logs/<name>.log
cd "$(dirname "$0")/.." || exit 1
n=$1; t=$2; shift 2
timeout "$t" build/mrkb/tacticbunnies.exe "$@" > build/logs/$n.log 2>&1
echo "exit $?"
