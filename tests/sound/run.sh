#!/bin/sh
# Plays a tone with an x86-64 program recompiled to ARM64 and compares what
# arrives at the player with what the program meant, bit by bit.
# Needs libasound2-dev. Usage: run.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); mkdir -p "$2"; cd "$2"
gcc -O2 -Wall -Wextra "$here/play.c" -o play -lasound -lm
"$here/../common/build-runner.sh" monarch-run
"$here/../../bridge/build-guest.sh" modules
"$here/../../tools/recompile.py" "$monarchc" modules "$PWD/play" "$PWD/modules/bridge/libasound.so.2"
for way in write map; do
  MONARCH_SOUND=$way.heard "${QEMU:-qemu-aarch64-static}" ./monarch-run modules ./play $way $way.expected || { echo "$way: exit code $?"; exit 1; }
  cmp $way.heard $way.expected
done
echo "sound: both ways to play arrive bit by bit"
