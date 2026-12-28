#!/bin/sh
# What a recompiled SDL game gets from the mouse and the gamepad of the X server inside
# monarch-run: player.c prints it, and it has to be what this script sends.
# Needs libsdl2-dev for x86-64. Usage: run.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); mkdir -p "$2"; cd "$2"
# shellcheck disable=SC2046
gcc -O2 -Wall "$here/player.c" -o player $(${SDL2_CONFIG:-sdl2-config} --cflags --libs)
"$here/../common/build-runner.sh" monarch-run 2> build.txt || { cat build.txt; exit 1; }
"$here/../../tools/recompile.py" "$monarchc" modules player

rm -rf ./screen; mkdir screen
env -i HOME="$PWD" MONARCH_SCREEN="640x360:$PWD/screen" SDL_VIDEODRIVER=x11 QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" \
  "${QEMU:-qemu-aarch64-static}" ./monarch-run modules ./player > got.txt 2> errors.txt & player=$!
trap 'kill -KILL $player 2>/dev/null || true' EXIT
for try in $(seq 300); do grep -q "relative mode" got.txt && break; sleep 0.1; done
grep -q "relative mode" got.txt || { echo "the program does not get as far as its window"; cat got.txt errors.txt; exit 1; }

say() { for line in "$@"; do echo "$line"; sleep 0.02; done > screen/input; }
sum() { sleep 0.3; say "button 1 1" "button 1 0"; }
say "move 1 1"; sum  # SDL does not count the first movement
for i in $(seq 40); do say "move -25 11"; done; sum
# A finger turns the camera, is lifted and comes down elsewhere.
say "place 100 100" "motion 130 90" "motion 200 50" "place 500 300" "motion 480 310"; sum
for button in 304 305 307 308 310 311 314 315 317 318; do say "pad $button 1" "pad $button 0"; done
say "pad 316 1"; sleep 0.5; say "pad 316 0"  # SDL makes this button last at least a quarter of a second
say "pad 0 -32768" "pad 0 0" "pad 1 16384" "pad 1 0" "pad 3 32767" "pad 3 0" "pad 4 -20000" "pad 4 0" "pad 2 255" "pad 2 0" "pad 5 51" "pad 5 0"
say "pad 16 -1" "pad 16 1" "pad 16 0" "pad 17 -1" "pad 17 1" "pad 17 0"
say "key 1 1"
for try in $(seq 50); do kill -0 $player 2>/dev/null || break; sleep 0.1; done
diff "$here/expected.txt" got.txt || { echo "the program got something else"; exit 1; }
echo "input: the mouse, a finger that turns the camera and all buttons and sticks of the gamepad arrive"
