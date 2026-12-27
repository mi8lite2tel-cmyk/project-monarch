#!/bin/sh
# Compares recompiled instructions with a real x86-64 processor. Usage: run.sh <monarchc> <work dir> [rounds]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); work=$2; rounds=${3:-2000}
mkdir -p "$work"; cd "$work"
python3 "$here/generate.py" cases.S cases.inc
gcc -c cases.S -o cases.o
gcc -shared -nostdlib -Wl,-z,noexecstack cases.o -o cases.so
g++ -std=c++20 -O1 -fno-pie -no-pie -I. "$here/driver.cpp" cases.o -o native
nm cases.so | awk '$2 == "T" { print $1, $3 }' > offsets.txt
./native "$rounds" > expected.txt
for memory in tso relaxed; do
  rm -rf "$memory"
  "$monarchc" cases.so -o "$memory" --target aarch64-linux-gnu --keep-flags --memory=$memory > "$memory.log" || { cat "$memory.log"; exit 1; }
  cat "$memory.log" | sed -n '1p;/not translated/,$p'
  aarch64-linux-gnu-g++ -std=c++20 -O1 -static -I. "$here/driver.cpp" "$here/../../runtime/runtime.cpp" "$memory"/*.o -o "arm-$memory"
  "${QEMU:-qemu-aarch64-static}" "./arm-$memory" "$rounds" > "actual-$memory.txt" || { tail -1 "actual-$memory.txt"; exit 1; }
  if diff expected.txt "actual-$memory.txt" > "diff-$memory.txt"; then
    echo "$memory: all $(wc -l < expected.txt) cases match on $rounds inputs each"
  else
    echo "$memory: $(grep -c '^>' "diff-$memory.txt") cases differ"; grep '^>' "diff-$memory.txt" | head -60; exit 1
  fi
done
