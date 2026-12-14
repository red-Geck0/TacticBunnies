#!/bin/sh
# Incremental developer build (tools/dev_build.py): lifted code and runtime -> build/mrkb/tacticbunnies.exe.
cd "$(dirname "$0")/.." && exec toolchain/python/python.exe -u tools/dev_build.py "$@"
