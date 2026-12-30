#!/bin/sh
# Runs the test programs with the runner built for Android: its C library, C++
# library and unwinder instead of the GNU ones. There is no Android system here
# to load libraries, so runner and recompiled files become one static program.
# Usage: ANDROID_NDK=<folder> run.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
monarchc=$(realpath "$1"); mkdir -p "$2"; cd "$2"
cxx=$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android30-clang++)
g++ -std=c++20 -O2 -no-pie "$here/../programs/exceptions.cpp" -o exceptions
g++ -std=c++20 -O2 "$here/../programs/threads.cpp" -o threads
gcc -O2 "$here/../programs/system.c" -o system -lm

# Another compiler makes other code.
version=$(sha256sum < "$monarchc")
[ "$(cat compiler 2> /dev/null)" = "$version" ] || { rm -f ./*.o ./*.contracts; echo "$version" > compiler; }

mkdir -p modules; : > files.inc; objects=; needs=
for f in $(ldd exceptions | grep -o '/lib[^ ]*' | sort -u) ./system ./threads ./exceptions; do
  hash=$("$monarchc" "$(realpath "$f")" --print-hash)
  if [ ! -e "$hash.o" ]; then
    # shellcheck disable=SC2086
    "$monarchc" "$(realpath "$f")" -o parts --program $needs --target aarch64-linux-gnu > "$hash.log"
    aarch64-linux-gnu-ld -r --force-group-allocation -o whole.o parts/*.o
    aarch64-linux-gnu-objcopy --localize-hidden --redefine-sym "monarch_export=monarch_export_$hash" whole.o "$hash.o"
    mv parts/contracts.txt "$hash.contracts"; rm -r parts whole.o
  fi
  : > "modules/$hash.so"  # the runner looks for the file, then calls dlopen
  echo "FILE($hash)" >> files.inc
  objects="$objects $hash.o"; needs="$needs --needs $hash.contracts"
done
# The address must not be the one that `exceptions` wants for itself.
# shellcheck disable=SC2086
"$cxx" -static -Wl,--image-base=0x5500000000 -std=c++20 -O2 -Wall -Wextra -Werror -I. "$here/linked_modules.cpp" "$root"/runner/main.cpp "$root"/runtime/*.cpp "$root"/host/paths.cpp "$root"/host/systemv.cpp "$root"/host/connections.cpp "$root"/bridge/x11/*.cpp "$root"/bridge/gamepad/gamepad.cpp $objects -o monarch-run

failed=0
for p in exceptions threads system; do
  code=0; timeout 60 "./$p" < /dev/null > "$p.expected" 2> /dev/null || code=$?
  arm=0; timeout -s KILL 120 "${QEMU:-qemu-aarch64-static}" ./monarch-run modules "./$p" < /dev/null > "$p.actual" 2> "$p.errors" || arm=$?
  if [ "$code" = "$arm" ] && cmp -s "$p.expected" "$p.actual"; then
    echo "$p: all $(wc -l < "$p.expected") lines and exit code $code match"
  else
    echo "$p: exit code $arm instead of $code"; diff "$p.expected" "$p.actual" | head -20; head -5 "$p.errors"; failed=1
  fi
done
exit $failed
