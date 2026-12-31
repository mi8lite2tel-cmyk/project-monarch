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

start() {
  env -i QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" "${QEMU:-qemu-aarch64-static}" ./phone "$PWD/assets" "$PWD/data" 1280 720 > app.txt 2>&1 & phone=$!
  for try in $(seq 300); do grep -qs "relative mode" data/log.txt && break; sleep 0.1; done
  grep -qs "relative mode" data/log.txt || { echo "the app does not get as far as its window"; cat app.txt data/log.txt; exit 1; }
}
trap 'kill -KILL $phone 2>/dev/null || true' EXIT
start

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
sed -n '/^told by/,$p' data/log.txt | grep -v "^  \|^monarch: \|^the mouse went\|^Java: \|^Xlib: \|^gamepads\|^known as" > got-app.txt
grep "^the mouse went" data/log.txt | tail -1 >> got-app.txt
diff "$here/expected-app.txt" got-app.txt || { echo "the program got something else"; exit 1; }
echo "input: a finger and a gamepad of the phone arrive too"

# Again with controls on the glass: walk, turn the camera, use something, and the menu, at which this program crashes.
echo controls >> assets/game/start; "$here/../../android/controls.py" assets/game
rm -rf ./data; mkdir data; start
finger() { say "motion $1 $2" "button 1 1"; sleep 0.2; say "motion $3 $4"; sleep 0.2; say "button 1 0"; sleep 0.2; }
finger 320 180 400 200  # the game takes the pointer
for try in $(seq 100); do grep -q "^layer Monarch stick: shown, painted" data/log.txt && break; sleep 0.1; done
grep -q "^layer Monarch controls: shown, painted, from 0 0 to 1280 720" data/log.txt && grep -q "^layer Monarch stick: shown, painted" data/log.txt || { echo "no controls on the screen"; cat data/log.txt; exit 1; }
finger 130 245 130 200  # W
finger 400 150 440 160  # looks around
finger 586 205 586 205  # E
# While nobody sees the program its clock stands still.
say "key 59 1" "key 59 0"; sleep 1; say "background 1 0"; sleep 5; say "background 0 0"; sleep 0.5; say "key 59 1" "key 59 0"; sleep 1
[ "$(grep -c "^time: nothing missed, waited well" data/log.txt)" = 2 ] || { echo "the program notices that it was away"; grep "^time" data/log.txt; exit 1; }
say "motion 604 32" "button 1 1"  # Escape; nobody is there any more to hear of the end of the touch
for try in $(seq 50); do kill -0 $phone 2>/dev/null || break; sleep 0.1; done
[ "$(grep -E "^(W|E) (down|up)|^crashed" data/log.txt | tr '\n' ' ')" = "W down W up E down E up crashed with signal 11, sum 125250 " ] || { echo "the controls send something else"; tail -20 data/log.txt; exit 1; }
[ "$(grep -c "^layer Monarch stick" data/log.txt)" -ge 3 ] || { echo "the stick does not follow the finger"; cat data/log.txt; exit 1; }
echo "input: so do the controls on the glass"
