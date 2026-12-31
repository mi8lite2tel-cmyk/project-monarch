#!/bin/sh
# Runs whole x86-64 programs, with their loader and libraries, as recompiled ARM64
# code and compares everything they print. Usage: run.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); work=$2
export QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}"
rm -rf "$work"; mkdir -p "$work"; cd "$work"
g++ -std=c++20 -O2 -no-pie "$here/exceptions.cpp" -o exceptions  # one program with a fixed address
g++ -std=c++20 -O2 "$here/threads.cpp" -o threads
gcc -O2 "$here/system.c" -o system -lm
# Without CET the linker makes another table for calls to libraries.
gcc -O2 -fcf-protection=none "$here/tails.c" -o tails-gcc
gcc -O2 -fcf-protection=none -no-pie "$here/tails.c" -o tails-fixed
clang-20 -O2 "$here/tails.c" -o tails-clang
for v in 1 2; do  # aligned to 2 MB like the libraries of old linkers, which the loader maps in another way
  mkdir "version$v"
  gcc -O2 -fPIC -shared -Wl,-z,max-page-size=0x200000 -DVERSION=$v "$here/library.c" -o "version$v/liblibrary.so"
done
gcc -O2 "$here/tables.c" "$here/tables.S" -o tables
gcc -O2 "$here/libraries.c" -o libraries -Lversion1 -llibrary
gcc -O2 -Wall -Wextra "$here/folders.c" -o folders
"$here/../common/build-runner.sh" monarch-run
LD_LIBRARY_PATH=version1 "$here/../../tools/recompile.py" "$monarchc" modules exceptions threads system libraries tails-gcc tails-fixed tails-clang tables folders version2/liblibrary.so > recompile.log
mkdir -p root/moved; cp version2/liblibrary.so root/moved  # the ARM run finds it through MONARCH_ROOT
failed=0
# Only `watch`, written in assembly for this, may be left without a contract.
slow=$("$monarchc" exceptions --program | awk '/^functions/ {all = $2 + 0} /^contracts/ {print all - $2 - $5}')
[ "$slow" = 1 ] || { echo "exceptions: $slow functions without a contract instead of 1"; failed=1; }
for p in exceptions threads system libraries tails-gcc tails-fixed tails-clang tables; do
  code=0; LD_LIBRARY_PATH=version2 timeout 60 "./$p" < /dev/null > "$p.expected" 2> /dev/null || code=$?
  arm=0; LD_LIBRARY_PATH=/moved MONARCH_ROOT="$PWD/root" timeout -s KILL 120 "${QEMU:-qemu-aarch64-static}" ./monarch-run modules "./$p" < /dev/null > "$p.actual" 2> "$p.errors" || arm=$?
  if [ "$code" = "$arm" ] && cmp -s "$p.expected" "$p.actual"; then
    echo "$p: all $(wc -l < "$p.expected") lines and exit code $code match"
  else
    echo "$p: exit code $arm instead of $code"; diff "$p.expected" "$p.actual" | head -20; head -5 "$p.errors"; failed=1
  fi
done
[ "$(grep -c 'looked for lib' libraries.errors)" = 1 ] && grep -q 'looked for libnowhere.so.5' libraries.errors || { echo "libraries: no note about the library that is nowhere"; failed=1; }
[ "$(grep -c 'monarch: signal 11, address 0x8' system.errors)" = 3 ] && grep -q 'called from' system.errors || { echo "system: the log does not say where the program crashed"; failed=1; }
mkdir -p own/home/steam steam/home/steam
./folders "$PWD/own/home/steam" > folders.expected
MONARCH_STEAM="$PWD/steam" timeout -s KILL 120 "${QEMU:-qemu-aarch64-static}" ./monarch-run modules ./folders /home/steam > folders.actual 2> folders.errors || true
if cmp -s folders.expected folders.actual && diff -r own steam; then
  echo "folders: settings and saves go to Steam's folder, all $(wc -l < folders.expected) lines match"
else
  echo "folders: something is different"; diff folders.expected folders.actual | head -20; head -5 folders.errors; failed=1
fi
exit $failed
