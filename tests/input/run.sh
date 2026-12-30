#!/bin/sh
# What a recompiled SDL game gets from the mouse and the gamepad of the X server inside
# monarch-run: player.c prints it, and it has to be what this script sends.
# Needs libsdl2-dev for x86-64. Usage: run.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); mkdir -p "$2"; cd "$2"
for program in player windows; do
  # shellcheck disable=SC2046
  gcc -O2 -Wall "$here/$program.c" -o $program $(${SDL2_CONFIG:-sdl2-config} --cflags --libs)
done
"$here/../common/build-runner.sh" monarch-run 2> build.txt || { cat build.txt; exit 1; }
VULKAN_XML=none "$here/../../bridge/build-guest.sh" modules
"$here/../../tools/recompile.py" "$monarchc" modules player windows "$PWD"/modules/bridge/*.so*

start() {
  rm -rf ./screen; mkdir screen
  env -i HOME="$PWD" MONARCH_SCREEN="640x360:$PWD/screen" SDL_VIDEODRIVER=x11 QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" \
    "${QEMU:-qemu-aarch64-static}" ./monarch-run modules "./$1" > got.txt 2> errors.txt & player=$!
}
start player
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

# The Back button of the phone goes from one window to the next.
start windows
shows() {  # the colour in the middle of the screen
  for try in $(seq 100); do
    python3 "$here/../common/screen.py" screen picture seen.ppm 2>/dev/null && [ "$(convert seen.ppm -format '%[hex:p{320,180}]' info:)" = "$1" ] && return
    sleep 0.1
  done
  echo "the window with colour $1 does not come to the front"; exit 1
}
shows 800000; say "button 1 1" "button 1 0"
for colour in 008000 800000; do say "next 0 0"; shows $colour; say "button 1 1" "button 1 0"; done
say "key 1 1"
wait $player || { echo "the program with two windows failed"; cat got.txt errors.txt; exit 1; }
printf 'a click in the %s window\n' second first second | diff - got.txt || { echo "the clicks went to another window"; exit 1; }
echo "windows: the player goes from one to the other"
