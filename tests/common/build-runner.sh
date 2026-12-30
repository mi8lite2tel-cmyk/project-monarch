#!/bin/sh
# Builds the ARM64 program that starts recompiled Linux programs. Usage: build-runner.sh <output>
# With the Vulkan headers and vk.xml it also gets the bridge to the Vulkan driver.
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
xml=${VULKAN_XML:-/usr/share/vulkan/registry/vk.xml}
set -- "$1" "$root"/runner/main.cpp "$root"/runtime/*.cpp "$root"/host/paths.cpp "$root"/host/systemv.cpp "$root"/host/connections.cpp "$root"/bridge/x11/*.cpp "$root"/bridge/sound/host.cpp "$root"/bridge/gamepad/gamepad.cpp
if [ -e "$xml" ]; then
  parts=$(mktemp -d); trap 'rm -r "$parts"' EXIT
  "$root/bridge/vulkan/generate.py" "$xml" "$parts"
  mkdir "$parts/include"; ln -s "${VULKAN_INCLUDE:-/usr/include}"/vulkan "${VULKAN_INCLUDE:-/usr/include}"/vk_video "$parts/include"
  set -- "$@" "$root/bridge/vulkan/host.cpp" -I"$parts" -I"$parts/include"
fi
out=$1; shift
"${MONARCH_LINKER:-aarch64-linux-gnu-g++}" -std=c++20 -O2 -Wall -Wextra -Werror "$@" -o "$out" -rdynamic -static-libstdc++ -ldl
