#!/bin/sh
# Builds the x86-64 halves of the bridges into <module dir>/bridge, where
# monarch-run looks for them. recompile.py has to translate them like other libraries.
# Usage: build-guest.sh <module dir>. Needs an x86-64 C compiler and the Vulkan headers with vk.xml.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=$1/bridge; mkdir -p "$out"
parts=$(mktemp -d); trap 'rm -r "$parts"' EXIT
"$here/vulkan/generate.py" "${VULKAN_XML:-/usr/share/vulkan/registry/vk.xml}" "$parts"
"${MONARCH_X86_CC:-gcc}" -std=c17 -O2 -Wall -Wextra -Werror -shared -fPIC -fvisibility=hidden -Wl,-soname,libvulkan.so.1 -I"$parts" "$here/vulkan/guest.c" -o "$out/libvulkan.so.1"
