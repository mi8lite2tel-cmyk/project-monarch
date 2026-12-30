#!/bin/sh
# Checks that Android's loader takes the libraries of the app (loader.py), then runs it on
# Linux with a stand-in for the phone (phone.cpp): unpacks the files of the APK, waits for
# the picture, taps "New Game" and looks for the answer.
# Usage: ANDROID_NDK=<folder> run.sh <app made by android/openttd.sh> <work dir> [<modules>]
# An app that translates the game itself needs <modules>, a folder with finished drafts:
# translator.cpp takes them from there. tests/android/install.sh checks the real translator.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
apk=$(realpath "$1"); mkdir -p "$2"; cd "$2"
"$here/build-phone.sh" phone
rm -rf ./assets ./data ./lib; mkdir data; unzip -q "$apk" 'assets/*' 'lib/*'
python3 "$here/loader.py" .
ready=
[ -z "${3:-}" ] || { ready=$(realpath "$3"); mkdir -p stand-in; aarch64-linux-gnu-g++ -std=c++20 -O2 -shared -fPIC "$here/translator.cpp" -o stand-in/libmonarchc.so; }
start() {
  env -i LD_LIBRARY_PATH="$PWD/stand-in" MONARCH_READY="$ready" MONARCH_SOUND="$PWD/sound.raw" QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" "${QEMU:-qemu-aarch64-static}" ./phone "$PWD/assets" "$PWD/data" 3200 1440 > output.txt 2>&1 & phone=$!
}
start
trap 'kill -KILL $phone' EXIT

# see <file> <x> <y> <colour>: waits until the game shows this colour there
see() {
  for try in $(seq 90); do
    kill -0 $phone 2>/dev/null || { echo "the app ended"; tail -5 output.txt data/log.txt; exit 1; }
    if timeout 10 python3 "$here/../common/screen.py" data picture "$1.ppm" 2>/dev/null; then
      [ "$(convert "$1.ppm" -format "%[hex:p{$2,$3}]" info:)" = "$4" ] && return
    fi
    sleep 1
  done
  echo "$1: no $4 at $2,$3 after $try tries"; exit 1
}
see menu 500 183 FCB030
python3 "$here/../common/screen.py" data 640,183
see answer 700 640 5C9C34
[ -s sound.raw ] || { echo "no sound"; exit 1; }
if [ -n "$ready" ]; then
  said() { grep -q "$1" data/log.txt || { echo "never said: $1"; exit 1; }; }
  for text in 'Preparing the game' 'Translating ' 'left\.' 'The game is ready' 'Translated in '; do said "$text"; done
  # When the player leaves, the app notes what the game was busy with. The next start uses that.
  echo "background 1 0" > data/input; sleep 3
  ls data/game/modules/*.counts > /dev/null || { echo "nothing counted"; exit 1; }
  sed -i '1s/.*/1/' data/game/modules/*.counts  # milliseconds: under QEMU a game needs many
  kill -KILL $phone; start
  see again 500 183 FCB030
  said 'Making the parts of the game faster'
  ! ls data/game/modules/*.counts > /dev/null 2>&1 || { echo "the functions were not translated again"; exit 1; }
  echo "app: makes the busy parts of the game faster at the second start"
fi
echo "app: starts from its files, shows the menu, answers a tap and plays sound"
