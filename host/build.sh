#!/bin/sh
# Builds the host. Usage: build.sh <result>; CXX is Clang with its target, for example
#   CXX="clang++-20 --target=aarch64-linux-gnu" or .../bin/aarch64-linux-android30-clang++
set -eu
here=$(cd "$(dirname "$0")" && pwd)
# 0x2000000000 is far from everything the kernel places by itself, also with addresses of 39 bits.
${CXX:-clang++-20 --target=aarch64-linux-gnu} -std=c++20 -O2 -Wall -Wextra -Werror -ffreestanding -fno-exceptions -fno-rtti \
  -fno-stack-protector -fno-pic -fno-pie -mgeneral-regs-only -fno-asynchronous-unwind-tables -mno-outline-atomics \
  -nostdlib -static -fuse-ld=lld -Wl,--image-base=0x2000000000,-z,max-page-size=16384,--build-id=none,-z,noexecstack \
  -o "$1" "$here/start.cpp" "$here/paths.cpp" "$here/filter.cpp" "$here/calls.cpp" "$here/systemv.cpp" "$here/connections.cpp" "$here/games.cpp"
