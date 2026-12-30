#!/bin/sh
# Builds the x86-64 halves of the bridges into <module dir>/bridge, where
# monarch-run looks for them. recompile.py has to translate them like other libraries.
# Usage: build-guest.sh <module dir>. Needs an x86-64 C compiler, and for Vulkan its headers with vk.xml.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=$1/bridge; mkdir -p "$out"
x86() { "${MONARCH_X86_CC:-gcc}" -std=gnu17 -O2 -Wall -Wextra -Werror -shared -fPIC -fvisibility=hidden "$@"; }
x86 -Wl,-soname,libasound.so.2 "$here/sound/guest.c" -o "$out/libasound.so.2"
x86 -Wl,-soname,libudev.so.1 "$here/devices/guest.c" -o "$out/libudev.so.1"
xml=${VULKAN_XML:-/usr/share/vulkan/registry/vk.xml}
[ -e "$xml" ] || exit 0
parts=$(mktemp -d); trap 'rm -r "$parts"' EXIT
"$here/vulkan/generate.py" "$xml" "$parts"
x86 -Wl,-soname,libvulkan.so.1 -I"$parts" "$here/vulkan/guest.c" -o "$out/libvulkan.so.1"
