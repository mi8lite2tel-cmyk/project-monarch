#!/bin/sh
# Plays OpenTTD in a window on a virtual screen: the original x86-64 program, the
# game recompiled to ARM64, and the same on the X server inside monarch-run, as on
# a phone. Clicks and types the same things in all and compares the pictures pixel by pixel.
# Run run.sh with the same work dir first. Needs xvfb, imagemagick and libxtst6.
# Usage: window.sh <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$(realpath "$1")
game=${OPENTTD:-/usr/games/openttd}; data=${OPENTTD_DATA:-/usr/share/games/openttd}
actions='389,11 640,300 key:Escape 516,11 key:BackSpace 900,11'
cd "$work"

# picture <file>: waits until the paused game has drawn everything, then saves the screen
picture() {
  tries=0; rm -f "$1" last.png
  while :; do
    if [ "$DISPLAY" = :0 ]; then python3 "$here/../common/screen.py" . picture now.ppm; convert now.ppm "$1"
    else import -display "$DISPLAY" -window root "$1"; fi
    [ "$(identify -format %k "$1")" -gt 100 ] && [ -f last.png ] && [ "$(compare -metric AE last.png "$1" null: 2>&1)" = 0 ] && return
    mv "$1" last.png; tries=$((tries + 1))
    [ $tries -lt 120 ] || { echo "no steady picture after $tries tries"; tail -5 output.txt; exit 1; }
    sleep 1
  done
}

# play <name> <display number, 0: the one inside monarch-run> <command...>: leaves 0.png, 1.png... in <name>
play() (
  name=$1; export DISPLAY=":$2"; shift 2
  rm -rf "./$name"; mkdir -p "$name/.local/share/openttd" "$name/.config/openttd"
  ln -s "$data"/* "$name/.local/share/openttd/"
  rm -f "$name/.local/share/openttd/scripts"; mkdir "$name/.local/share/openttd/scripts"
  echo pause > "$name/.local/share/openttd/scripts/game_start.scr"
  cd "$name"
  if [ "$DISPLAY" = :0 ]; then screen= own="MONARCH_SCREEN=1280x720:$PWD"
  else
    own=
    Xvfb "$DISPLAY" -screen 0 1280x720x24 -nolisten tcp > screen.txt 2>&1 & screen=$!
    trap 'kill $screen' EXIT
    sleep 1
  fi
  env -i ${own:+"$own"} PATH="$PATH" HOME="$PWD" LANG=C DISPLAY="$DISPLAY" SDL_VIDEODRIVER=x11 QEMU_LD_PREFIX="${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" \
    "$@" -v sdl -s null -m null -r 1280x720 -g "$data/baseset/opntitle.dat" > output.txt 2>&1 & player=$!
  trap 'kill -KILL $player; [ -z "$screen" ] || kill $screen' EXIT
  picture 0.png
  step=0
  for action in $actions; do
    step=$((step + 1))
    if [ "$DISPLAY" = :0 ]; then python3 "$here/../common/screen.py" . "$action"
    else python3 "$here/input.py" "$DISPLAY" "$action"; fi
    picture $step.png
  done
)

play window-x86 97 "$game"
play window-arm 98 "${QEMU:-qemu-aarch64-static}" "$work/monarch-run" "$work/modules" "$game"
play window-own 0 "${QEMU:-qemu-aarch64-static}" "$work/monarch-run" "$work/modules" "$game"
for picture in window-x86/[0-9]*.png; do
  for other in window-arm window-own; do
    different=$(compare -metric AE "$picture" "$other/$(basename "$picture")" null: 2>&1) || true
    [ "$different" = 0 ] || { echo "$other/$(basename "$picture"): $different pixels differ"; exit 1; }
  done
done
echo "window: all $(ls window-x86/[0-9]*.png | wc -l) pictures are identical"
