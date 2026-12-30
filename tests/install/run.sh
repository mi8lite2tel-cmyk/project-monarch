#!/bin/sh
# Lets monarchc translate a program with its loader and libraries by itself, as the
# phone does, stops it in the middle and lets it go on. Usage: run.sh <monarchc> <work dir>
# MONARCH_OPTIONS holds more options for monarchc.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); work=$2
export QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}"
rm -rf "$work"; mkdir -p "$work"; cd "$work"
# Another system under root/. Library one is named only by library two, which knows its folder.
mkdir -p root/lib64 root/game/libs/more
cp -L /lib64/ld-linux-x86-64.so.2 root/lib64
gcc -O2 -fPIC -shared -nostdlib -DONE "$here/program.c" -Wl,-soname,libone.so.1 -o root/game/libs/more/libone.so.1.5
ln -s libone.so.1.5 root/game/libs/more/libone.so.1
gcc -O2 -fPIC -shared -nostdlib -DTWO "$here/program.c" root/game/libs/more/libone.so.1 -Wl,-soname,libtwo.so,--enable-new-dtags,-rpath,'$ORIGIN/more' -o root/game/libs/libtwo.so
gcc -O2 -fPIE -pie -nostdlib "$here/program.c" root/game/libs/libtwo.so -Wl,--allow-shlib-undefined,--enable-new-dtags,-rpath,'$ORIGIN/libs' -o root/game/program
"$here/../common/build-runner.sh" monarch-run
install() { exec "$monarchc" --install "$1" --root "$PWD/root" --builtins "$(aarch64-linux-gnu-gcc -print-libgcc-file-name)" --target aarch64-linux-gnu --jobs "$2" ${MONARCH_OPTIONS:-} root/game/program; }

(install whole 4) > whole.log
grep -q '^4 files, 4 translated now' whole.log || { echo "not the four files:"; tail -1 whole.log; exit 1; }
root/game/program > expected || true
code=0; MONARCH_ROOT="$PWD/root" "${QEMU:-qemu-aarch64-static}" ./monarch-run whole root/game/program > actual 2> errors || code=$?
cmp expected actual && [ "$code" = 7 ] || { echo "exit code $code instead of 7"; head -5 errors; exit 1; }

install halves 1 > /dev/null & pid=$!
while kill -0 $pid && ! ls halves/*.parts/part*.o > /dev/null 2>&1; do sleep 0.05; done
kill -KILL $pid || { echo "the first half was too long"; exit 1; }
wait $pid 2> /dev/null || true
half=$(ls halves/*.parts/part*.o)
(install halves 4) > halves.log
diff -r whole halves
again=$(install halves 4)
case $again in "4 files, 0 translated now"*) ;; *) echo "translated again: $again"; exit 1;; esac
echo "install: 4 files translated, stopped after $(echo "$half" | wc -l) objects and finished, same result"
