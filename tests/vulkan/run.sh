#!/bin/sh
# Draws a picture with Vulkan, once as a native ARM64 program and once as an
# x86-64 program recompiled to ARM64 that reaches the same driver over the bridge.
# Needs libvulkan-dev, glslang-tools and an ARM64 system with a Vulkan driver in
# QEMU_LD_PREFIX, for example the arm64 packages libvulkan1 and mesa-vulkan-drivers.
# Usage: run.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); mkdir -p "$2"; cd "$2"
qemu=${QEMU:-qemu-aarch64-static}

mkdir -p include; rm -f shaders.h
[ -e include/vulkan ] || ln -s /usr/include/vulkan /usr/include/vk_video include
for kind in comp vert frag; do
  glslangValidator -V --vn "shader_$kind" -o "$kind.h" "$here/shader.$kind" > glslang.txt || { cat glslang.txt; exit 1; }
  cat "$kind.h" >> shaders.h
done
gcc -O2 -Wall -Wextra -Wno-missing-field-initializers -I. -Iinclude "$here/draw.c" -o draw-x86 -lm
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -Wno-missing-field-initializers -I. -Iinclude "$here/draw.c" -o draw-arm -lm
"$here/../common/build-runner.sh" monarch-run
"$here/../../bridge/build-guest.sh" modules
"$here/../../tools/recompile.py" "$monarchc" modules "$PWD/draw-x86" "$PWD/modules/bridge/libvulkan.so.1"

"$qemu" ./draw-arm native.ppm > native.txt 2>&1 || { cat native.txt; exit 1; }
"$qemu" ./monarch-run modules ./draw-x86 bridge.ppm > bridge.txt 2>&1 || { cat bridge.txt; exit 1; }
cmp native.txt bridge.txt
cmp native.ppm bridge.ppm
echo "vulkan: $(grep -c . bridge.txt) lines of output and all pixels are identical"
