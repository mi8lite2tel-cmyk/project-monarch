#!/bin/sh
# Builds the ARM64 program that starts recompiled Linux programs. Usage: build-runner.sh <output>
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
"${MONARCH_LINKER:-aarch64-linux-gnu-g++}" -std=c++20 -O2 -Wall -Wextra -Werror "$root"/runner/main.cpp "$root"/runtime/*.cpp -o "$1" -rdynamic -ldl -lpthread
