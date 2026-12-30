#!/bin/sh
# The same program inside the Android app, on Linux with the stand-in for the phone: fingers
# and a gamepad arrive as Android describes them.
# Usage: ANDROID_NDK=<folder> app.sh <work dir of run.sh>
set -eu
here=$(cd "$(dirname "$0")" && pwd); cd "$1"
"$here/../app/build-phone.sh" phone 2> build.txt || { cat build.txt; exit 1; }
rm -rf ./assets ./data; mkdir -p assets/game/root data
cp player assets/game/root/player
mkdir -p assets/game/modules/bridge; cp modules/*.so assets/game/modules/; cp modules/bridge/libudev.so.1 assets/game/modules/bridge/
printf 'height 360\nset SDL_VIDEODRIVER=x11\nset SDL_AUDIODRIVER=dummy\nrun {game}/root/player\n' > assets/game/start
(cd assets/game; echo test; find root modules -type f) > files.txt; mv files.txt assets/game/files

env -i QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" "${QEMU:-qemu-aarch64-static}" ./phone "$PWD/assets" "$PWD/data" 1280 720 > app.txt 2>&1 & phone=$!
trap 'kill -KILL $phone 2>/dev/null || true' EXIT
for try in $(seq 300); do grep -qs "relative mode" data/log.txt && break; sleep 0.1; done
grep -qs "relative mode" data/log.txt || { echo "the app does not get as far as its window"; cat app.txt data/log.txt; exit 1; }

kill -QUIT $phone  # Android asks what the app is doing
for try in $(seq 50); do grep -qs "^Java: here" data/log.txt && break; sleep 0.1; done
grep -qs "^Java: here" data/log.txt || { echo "the question of Android did not arrive"; tail -5 app.txt data/log.txt; exit 1; }

say() { sleep 0.05; printf '%s\n' "$@" > data/input; }
tap() { sleep 0.5; say "button 1 1" "button 1 0"; sleep 0.5; }
say "motion 320 180" "button 1 1" "motion 400 200" "motion 420 210" "button 1 0"; tap  # the game takes the pointer
say "motion 100 100" "button 1 1" "motion 160 100" "motion 200 140" "button 1 0"; tap
for button in 96 97 99 100 102 103 104 109 108 106 107 19 20 21 22; do say "padkey $button 1"; say "padkey $button 0"; done
for axis in 0 1 11 14 15 16 17 22; do say "padaxis $axis 1000"; say "padaxis $axis 0"; done
say "key 1 1"
for try in $(seq 50); do kill -0 $phone 2>/dev/null || break; sleep 0.1; done
sed -n '/^told by/,$p' data/log.txt | grep -v "^monarch: \|^the mouse went\|^Java: \|^Xlib: \|^gamepads\|^known as" > got-app.txt
grep "^the mouse went" data/log.txt | tail -1 >> got-app.txt
diff "$here/expected-app.txt" got-app.txt || { echo "the program got something else"; exit 1; }
echo "input: a finger and a gamepad of the phone arrive too"
