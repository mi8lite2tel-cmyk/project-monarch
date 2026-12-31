#!/bin/sh
# Usage: run.sh <work dir> <Vulkan driver of this computer that needs no window>
set -eu
here=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1"; cd "$1"
"${CXX:-clang++-20}" -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize=function -fno-sanitize-recover=undefined -Wall -Wextra -Werror "$here/test.cpp" "$here/../../bridge/vulkan/own_driver.cpp" -ldl -o test
ASAN_OPTIONS=detect_leaks=0 ./test "$2"  # the driver keeps some memory
