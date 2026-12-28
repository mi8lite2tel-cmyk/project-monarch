#!/bin/sh
# Takes the window away from a Vulkan program and gives it a new one, as Android does
# when the player leaves an app and comes back. The program is vkcube from the package
# vulkan-tools, recompiled, on the X server inside monarch-run. It knows nothing of this:
# it has to stand still meanwhile and go on in the new window.
# Needs Xvfb, ImageMagick and what run.sh needs. Usage: hidden.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); mkdir -p "$2"; cd "$2"
"$here/../common/build-runner.sh" monarch-run 2> build.txt || { cat build.txt; exit 1; }
"$here/../../bridge/build-guest.sh" modules
"$here/../../tools/recompile.py" "$monarchc" modules "$(command -v vkcube)" "$PWD/modules/bridge/libvulkan.so.1"

display=${TEST_DISPLAY:-:78}
rm -rf ./screen; mkdir screen
Xvfb "$display" -screen 0 640x480x24 -nolisten tcp > xvfb.txt 2>&1 & server=$!
trap 'kill $server' EXIT
for try in $(seq 50); do [ -S "/tmp/.X11-unix/X${display#:}" ] && break; sleep 0.2; done
env -i HOME="$PWD" MONARCH_SCREEN="640x480:$PWD/screen" MONARCH_SCREEN_DISPLAY="$display" QEMU_LD_PREFIX="${QEMU_LD_PREFIX:?}" \
  VK_DRIVER_FILES="$(echo "$QEMU_LD_PREFIX"/usr/share/vulkan/icd.d/lvp_icd*.json)" \
  "${QEMU:-qemu-aarch64-static}" ./monarch-run modules "$(command -v vkcube)" --width 640 --height 480 > output.txt 2>&1 & cube=$!
trap 'kill -KILL $cube 2> /dev/null || true; kill $server' EXIT

picture() { import -display "$display" -window root "$1.png"; }
# turns <when>: the cube is there and moves
turns() {
  for try in $(seq 40); do
    kill -0 $cube 2>/dev/null || { echo "vkcube ended $1"; cat output.txt; exit 1; }
    picture one; sleep 0.5; picture two
    [ "$(identify -format %k two.png)" -gt 100 ] && ! cmp -s one.png two.png && return
  done
  echo "the cube does not turn $1"; exit 1
}
processor_time() { awk '{print $14 + $15}' /proc/$cube/stat; }

turns "at first"
for round in 1 2; do
  echo "background 1 0" > screen/input
  python3 "$here/../common/destroy_windows.py" "$display" > destroyed.txt
  sleep 1; before=$(processor_time); sleep 2; after=$(processor_time)
  [ $((after - before)) -le 10 ] || { echo "vkcube works on without a window"; exit 1; }
  echo "background 0 0" > screen/input
  turns "after losing its window ($round)"
done
echo "vulkan: the program stands still without a window and goes on in a new one, twice"
