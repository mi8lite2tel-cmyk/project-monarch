#!/bin/sh
# Builds the app for Linux on ARM64 together with a stand-in for the phone (phone.cpp).
# Usage: ANDROID_NDK=<folder> build-phone.sh <output>
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$here/../..
include=$(mktemp -d); trap 'rm -r "$include"' EXIT
headers=$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/sysroot/usr/include)
ln -s "$headers/android" "$include/android"; ln -s "$headers/jni.h" "$include/jni.h"
aarch64-linux-gnu-g++ -std=c++20 -O2 -Wall -Wextra -Werror -include "$here/ndk_on_linux.h" -idirafter "$include" "$here/phone.cpp" \
  "$root"/android/*.cpp "$root"/compiler/busy.cpp "$root"/runtime/*.cpp "$root"/bridge/x11/server.cpp "$root"/bridge/sound/host.cpp "$root"/bridge/gamepad/gamepad.cpp \
  -o "$1" -rdynamic -static-libstdc++ -ldl
