#!/bin/sh
# Recompiles an x86-64 library of this system and compares its output with the original.
# Usage: check-library.sh <monarchc> <work dir> <library> <driver.cpp>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); work=$2; driver=$(realpath "$4")
mkdir -p "$work"; cd "$work"
lib=$(realpath "/usr/lib/x86_64-linux-gnu/$3")
nm -D --defined-only "$lib" | awk '$2 == "T" { print $1, $3 }' > exports.txt
g++ -std=c++20 -O1 -w "$driver" -o native -ldl
./native "$lib" > expected.txt

# check <name> <monarchc options>: recompile, run, compare
check() {
  name=$1; shift
  rm -rf "$name"
  "$monarchc" "$lib" -o "$name" --target aarch64-linux-gnu "$@" > "$name.log" || { cat "$name.log"; exit 1; }
  aarch64-linux-gnu-g++ -std=c++20 -O1 -w -static "$driver" "$here"/../../runtime/*.cpp "$here"/../../host/paths.cpp "$here"/../../host/systemv.cpp "$here"/../../host/connections.cpp "$name"/*.o -o "arm-$name"
  "${QEMU:-qemu-aarch64-static}" "./arm-$name" exports.txt "$name.addresses" > "actual-$name.txt"
  cmp expected.txt "actual-$name.txt"
  echo "$name: output of $(basename "$lib") is identical ($(wc -l < expected.txt) lines)"
}

check relaxed --memory=relaxed
# Registers that the contracts call unused hold garbage here instead of leftovers.
check junk --memory=relaxed --junk
check tso --memory=tso
# Second build of the ordered version, using what the first run learned.
"$here/../../tools/misaligned_profile.py" arm-tso tso.addresses > misaligned.txt
check profiled --memory=tso --misaligned misaligned.txt
