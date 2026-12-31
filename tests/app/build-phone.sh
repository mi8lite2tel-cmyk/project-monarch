#!/bin/sh
# Builds the app for Linux on ARM64 together with a stand-in for the phone (phone.cpp).
# Usage: ANDROID_NDK=<folder> build-phone.sh <output> [<web.cpp>]
# With a stand-in for android/web.cpp only the start of the app: lib/libmonarch-start.so (android/start) beside
# the output, which looks for updates and starts lib/libmonarch.so.
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$here/../..
include=$(mktemp -d); trap 'rm -r "$include"' EXIT
headers=$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/sysroot/usr/include)
ln -s "$headers/android" "$include/android"; ln -s "$headers/jni.h" "$include/jni.h"
for h in zlib.h zconf.h; do ln -s "$headers/$h" "$include/$h"; done
zlib=$(find -L "${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" -name libz.so.1 2> /dev/null | head -n 1)
build() { aarch64-linux-gnu-g++ -std=c++20 -O2 -Wall -Wextra -Werror -include "$here/ndk_on_linux.h" -idirafter "$include" "$@" -static-libstdc++ "$zlib" -ldl; }
if [ -n "${2:-}" ]; then
  mkdir -p "$(dirname "$1")/lib"; lib=$(cd "$(dirname "$1")/lib" && pwd)
  build -shared -fPIC -fvisibility=hidden -DMONARCH_BUILD='"73"' "$root/android/start/start.cpp" "$2" "$root/android/progress.cpp" "$root"/update/*.cpp "$root/steam/sha256.cpp" -o "$lib/libmonarch-start.so"
  build "$here/phone.cpp" -o "$1" -rdynamic "$lib/libmonarch-start.so" -Wl,-rpath,"$lib" -Wl,--allow-shlib-undefined
  exit
fi
build "$here/phone.cpp" \
  "$root"/android/*.cpp "$root"/steam/*.cpp "$root"/compiler/busy.cpp "$root"/runtime/*.cpp "$root"/host/paths.cpp "$root"/host/systemv.cpp "$root"/host/connections.cpp "$root"/bridge/x11/*.cpp "$root"/bridge/sound/host.cpp "$root"/bridge/gamepad/gamepad.cpp \
  -o "$1" -rdynamic
