#!/bin/sh
# Code that monarchc did not find is translated when the program jumps there, and stays for the next start.
# Usage: run.sh <monarchc> <work dir>. MONARCH_OPTIONS holds more options for monarchc.
set -eu
here=$(cd "$(dirname "$0")" && pwd); monarchc=$(realpath "$1"); mkdir -p "$2"; cd "$2"
export QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}"
"$here/../common/build-runner.sh" monarch-run
to="--builtins $(aarch64-linux-gnu-gcc -print-libgcc-file-name) --target aarch64-linux-gnu"
for kind in -no-pie -pie; do
  rm -rf modules; g++ -O2 $kind "$here/program.cpp" -o program; ./program > expected
  "$monarchc" --install modules $to ${MONARCH_OPTIONS:-} program > install.log
  run() { "${QEMU:-qemu-aarch64-static}" ./monarch-run modules ./program > actual 2> errors; }
  if run; then echo "nothing was missing"; exit 1; fi
  grep -q 'jump to unknown code' errors || { echo "ended in another way"; cat errors; exit 1; }
  export MONARCH_TRANSLATE="$monarchc --install modules $to --more \$1 \$0; true"
  run && cmp expected actual && [ "$(grep -c 'translating it now' errors)" = 3 ] || { echo "$kind: did not go on"; cat errors; diff expected actual; exit 1; }
  unset MONARCH_TRANSLATE
  run && cmp expected actual && ! grep -q . errors || { echo "$kind: the pieces did not stay"; cat errors; exit 1; }
done
echo "pieces: code that was missing is translated when the program needs it"
