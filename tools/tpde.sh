#!/bin/sh
# Gets TPDE (https://tpde.org), which makes the code of drafts, with the changes in
# compiler/tpde.patch, and builds it. Usage: tpde.sh <folder>
# Then build monarchc with cmake -DTPDE=<folder>. Needs git, cmake 3.25, ninja and Clang 20.
set -eu
patch=$(cd "$(dirname "$0")" && pwd)/../compiler/tpde.patch
mkdir -p "$1"; cd "$1"
if [ ! -e src/.patched ]; then
  rm -rf src; git init -q src
  git -C src fetch -q --depth 1 https://github.com/tpde2/tpde 0f48fc63dad71364ad91c10c6de69cd56e7fc6da
  git -C src checkout -q FETCH_HEAD
  git -C src submodule update -q --init --depth 1 deps/fadec deps/disarm
  git -C src apply "$patch"
  touch src/.patched
fi
cmake -G Ninja -S src -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-20 -DCMAKE_CXX_COMPILER=clang++-20 -DLLVM_DIR=/usr/lib/llvm-20/lib/cmake/llvm \
  -DTPDE_TARGETS=aarch64 -DTPDE_LOGGING=OFF -DTPDE_INCLUDE_TESTS=OFF -DTPDE_ENABLE_LLVM_PLUGIN=OFF > cmake.log
ninja -C build tpde_llvm tpde fadec disarm64
echo "Now: cmake -DTPDE=$PWD ..."
