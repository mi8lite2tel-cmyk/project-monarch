#!/bin/sh
# Drives a race of four computer players in SuperTuxKart without graphics, once
# as the original x86-64 program and once recompiled to ARM64. The game picks the
# rivals at random and its threads never meet the same way twice, so no two races
# are equal: the test asks that everybody finishes in about the same time.
# Needs the package supertuxkart. Usage: run.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); mkdir -p "$2"; work=$(realpath "$2")
game=${SUPERTUXKART:-/usr/games/supertuxkart}
cd "$work"
"$here/../common/build-runner.sh" monarch-run
"$here/../../tools/recompile.py" "$monarchc" modules "$game"

# race <name> <command...>: prints how many finished, and the best and the worst time in seconds
race() {
  name=$1; shift
  rm -rf "./$name"; mkdir "$name"
  (cd "$name" && env -i PATH="$PATH" HOME="$work/$name" LANG=C QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" SDL_AUDIODRIVER=dummy \
    SUPERTUXKART_DATADIR="${SUPERTUXKART_DATA:-/usr/share/games/supertuxkart}" \
    "$@" --no-graphics --profile-laps=1 --track=lighthouse --numkarts=4 --laps=1 > output.txt 2>&1) || { tail -5 "$name/output.txt" >&2; exit 1; }
  sed -n 's/.*profile: [^ ]*  *[1-4]  *[1-4]  *\([0-9.]*\) .*/\1/p' "$name/output.txt" | sort -n |
    awk 'NR == 1 { best = $1 } { worst = $1 } END { print NR, best, worst }'
}

original=$(race x86 "$game")
recompiled=$(race arm "${QEMU:-qemu-aarch64-static}" "$work/monarch-run" "$work/modules" "$game")
echo "karts, best and worst time: original $original, recompiled $recompiled"
echo "$original $recompiled" | awk '{ exit !($1 == 4 && $4 == 4 && $5 > 0.75 * $2 && $6 < 1.25 * $3) }'
