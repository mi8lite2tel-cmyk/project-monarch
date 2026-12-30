#!/bin/sh
# Plays OpenTTD without a window, once as the original x86-64 program and once
# recompiled to ARM64, and compares the savegame of every month.
# Needs the packages openttd and openttd-opengfx.
# Usage: run.sh <monarchc> <work dir> [ticks on the title map] [ticks on a new map]
# MODULES=<folder>: use what monarchc --install has made there.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); mkdir -p "$2"; work=$(realpath "$2"); title=${3:-6000}; fresh=${4:-40000}
game=${OPENTTD:-/usr/games/openttd}; data=${OPENTTD_DATA:-/usr/share/games/openttd}
modules=${MODULES:+$(realpath "$MODULES")}
cd "$work"
"$here/../common/build-runner.sh" monarch-run
[ -n "$modules" ] || { modules=$work/modules; "$here/../../tools/recompile.py" "$monarchc" modules "$game"; }

# play <name> <ticks> <command...>: leaves the savegames in <name>/.local/share/openttd/save/autosave
play() {
  name=$1; ticks=$2; shift 2
  rm -rf "./$name"; mkdir -p "$name/.local/share/openttd" "$name/.config/openttd"
  ln -s "$data"/* "$name/.local/share/openttd/"
  cat > "$name/.config/openttd/openttd.cfg" <<C
[misc]
savegame_format = none
[gui]
autosave = monthly
threaded_saves = false
[difficulty]
max_no_competitors = 0
industry_density = 3
number_towns = 3
C
  (cd "$name" && env -i PATH="$PATH" HOME="$work/$name" LANG=C QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" \
    "$@" -v "null:ticks=$ticks" -s null -m null -b 8bpp-simple > output.txt 2>&1) || { tail -5 "$name/output.txt"; exit 1; }
  (cd "$name/.local/share/openttd/save/autosave" && sha256sum ./*.sav) > "$name.sums"
}

# compare <name> <ticks> <game arguments...>
compare() {
  map=$1; time=$2; shift 2
  play "$map-x86" "$time" "$game" "$@"
  play "$map-arm" "$time" "${QEMU:-qemu-aarch64-static}" "$work/monarch-run" "$modules" "$game" "$@"
  if diff "$map-x86.sums" "$map-arm.sums" > "$map.diff"; then
    echo "$map: all $(wc -l < "$map-x86.sums") savegames are identical after $time ticks"
  else
    echo "$map: savegames differ"; cat "$map.diff"; exit 1
  fi
}

compare title "$title" -g "$data/baseset/opntitle.dat"
compare fresh "$fresh" -g -G 777
