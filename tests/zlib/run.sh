#!/bin/sh
# Recompiles the system's x86-64 libz.so.1 and compares its output with the original.
# Usage: run.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); work=$2
mkdir -p "$work"; cd "$work"
lib=${LIBZ:-$(realpath /usr/lib/x86_64-linux-gnu/libz.so.1)}
nm -D --defined-only "$lib" | awk '$2 == "T" { print $1, $3 }' > exports.txt
g++ -std=c++20 -O1 -w "$here/driver.cpp" -o native -ldl
./native "$lib" > expected.txt

# check <name> <monarchc options>: recompile, run, compare
check() {
  name=$1; shift
  rm -rf "$name"
  "$monarchc" "$lib" -o "$name" --target aarch64-linux-gnu "$@" > "$name.log" || { cat "$name.log"; exit 1; }
  aarch64-linux-gnu-g++ -std=c++20 -O1 -w -static "$here/driver.cpp" "$here/../../runtime/runtime.cpp" "$name"/*.o -o "arm-$name"
  "${QEMU:-qemu-aarch64-static}" "./arm-$name" exports.txt "$name.addresses" > "actual-$name.txt"
  cmp expected.txt "actual-$name.txt"
  echo "$name: output of $(basename "$lib") is identical ($(wc -l < expected.txt) lines)"
}

check relaxed --memory=relaxed
check tso --memory=tso
# Second build of the ordered version, using what the first run learned.
"$here/../../tools/misaligned-profile.sh" arm-tso tso.addresses > misaligned.txt
check profiled --memory=tso --misaligned misaligned.txt
