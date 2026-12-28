#!/bin/sh
# Checks that Android's loader takes the libraries of the app (loader.py), then runs it on
# Linux with a stand-in for the phone (phone.cpp): unpacks the files of the APK, waits for
# the picture, taps "New Game" and looks for the answer.
# Usage: ANDROID_NDK=<folder> run.sh <app made by android/openttd.sh> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$here/../..
apk=$(realpath "$1"); mkdir -p "$2"; cd "$2"
headers=$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/sysroot/usr/include)
mkdir -p include; ln -sfn "$headers/android" include/android; ln -sf "$headers/jni.h" include/jni.h
aarch64-linux-gnu-g++ -std=c++20 -O2 -Wall -Wextra -Werror -include "$here/ndk_on_linux.h" -idirafter include "$here/phone.cpp" \
  "$root"/android/*.cpp "$root"/runtime/*.cpp "$root"/bridge/x11/server.cpp "$root"/bridge/sound/host.cpp -o phone -rdynamic -static-libstdc++ -ldl
rm -rf ./assets ./data ./lib; mkdir data; unzip -q "$apk" 'assets/*' 'lib/*'
python3 "$here/loader.py" .
env -i MONARCH_SOUND="$PWD/sound.raw" QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" "${QEMU:-qemu-aarch64-static}" ./phone "$PWD/assets" "$PWD/data" 3200 1440 > output.txt 2>&1 & phone=$!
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
echo "app: starts from its files, shows the menu, answers a tap and plays sound"
