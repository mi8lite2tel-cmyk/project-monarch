#!/bin/sh
# Compares recompiled instructions with a real x86-64 processor. Usage: run.sh <monarchc> <work dir> [rounds]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); work=$2; rounds=${3:-2000}
mkdir -p "$work"; cd "$work"
python3 "$here/generate.py" cases.S cases.inc
# The program needs SSE4.2, like every x86-64 processor since 2009.
gcc -c cases.S -o cases.o
gcc -shared -nostdlib -Wl,-z,noexecstack cases.o -o cases.so
g++ -std=c++20 -O1 -fno-pie -no-pie -I. "$here/driver.cpp" cases.o -o native
nm cases.so | awk '$2 == "T" { print $1, $3 }' > offsets.txt
# The same code as a program with a fixed address and no relocations, like many games.
base=0x10000000
gcc -no-pie -nostdlib -rdynamic -Wl,--no-as-needed,-z,noexecstack,-e,t0,-Ttext-segment=$base cases.o cases.so -o cases-fixed
nm cases-fixed | awk '$2 == "T" { print $1, $3 }' | python3 -c "
import sys
for line in sys.stdin:
    a, name = line.split(); print(f'{int(a, 16) - $base:x}', name)" > offsets-fixed.txt
./native "$rounds" > expected.txt

# check <name> <program> <offsets> <monarchc options>
check() {
  name=$1; program=$2; offsets=$3; shift 3
  rm -rf "$name"
  "$monarchc" "$program" -o "$name" --target aarch64-linux-gnu --keep-flags "$@" > "$name.log" || { cat "$name.log"; exit 1; }
  sed -n '/partly translated/,$p' "$name.log"
  aarch64-linux-gnu-g++ -std=c++20 -O1 -static -I. "$here/driver.cpp" "$here"/../../runtime/*.cpp "$here"/../../host/paths.cpp "$here"/../../host/systemv.cpp "$here"/../../host/connections.cpp "$name"/*.o -o "arm-$name"
  "${QEMU:-qemu-aarch64-static}" "./arm-$name" "$rounds" -1 "$offsets" > "actual-$name.txt" || { tail -1 "actual-$name.txt"; exit 1; }
  if diff expected.txt "actual-$name.txt" > "diff-$name.txt"; then
    echo "$name: all $(wc -l < expected.txt) cases match on $rounds inputs each"
  else
    echo "$name: $(grep -c '^>' "diff-$name.txt") cases differ"; grep '^>' "diff-$name.txt" | head -60; exit 1
  fi
}

check tso cases.so offsets.txt --memory=tso
check relaxed cases.so offsets.txt --memory=relaxed
check fixed cases-fixed offsets-fixed.txt --memory=relaxed
# Once more with the quick code of a draft, if monarchc was built for that.
[ -z "${MONARCH_DRAFT:-}" ] || check draft cases.so offsets.txt --memory=tso --draft
