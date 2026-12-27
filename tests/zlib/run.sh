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
for memory in tso relaxed; do
  rm -rf "$memory"
  "$monarchc" "$lib" -o "$memory" --target aarch64-linux-gnu --memory=$memory > "$memory.log" || { cat "$memory.log"; exit 1; }
  aarch64-linux-gnu-g++ -std=c++20 -O1 -w -static "$here/driver.cpp" "$here/../../runtime/runtime.cpp" "$memory"/*.o -o "arm-$memory"
  "${QEMU:-qemu-aarch64-static}" "./arm-$memory" exports.txt > "actual-$memory.txt"
  cmp expected.txt "actual-$memory.txt"
  echo "$memory: output of $(basename "$lib") is identical ($(wc -l < expected.txt) lines)"
done
