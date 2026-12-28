#!/bin/sh
# Builds monarchc as a library for Android, so that an app can translate games by itself.
# Usage: ANDROID_NDK=<folder> translator.sh <LLVM source> <Zydis source> <work dir> <libmonarchc.so>
# Take LLVM in the version of the installed llvm-20-dev: its llvm-tblgen is used here. LLVM
# needs an hour on four cores, once: it stays in the work dir. Needs cmake and ninja too.
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$here/..
llvm=$(realpath "$1"); zydis=$(realpath "$2"); mkdir -p "$3"; work=$(realpath "$3"); out=$(realpath "$4")
bin=$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/bin); target=aarch64-linux-android30

[ -e "$work/llvm/build.ninja" ] || cmake -G Ninja -S "$llvm/llvm" -B "$work/llvm" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_static \
  -DLLVM_ENABLE_PROJECTS=lld -DLLVM_TARGETS_TO_BUILD=AArch64 -DLLVM_DEFAULT_TARGET_TRIPLE=aarch64-linux-android29 -DLLVM_HOST_TRIPLE=aarch64-linux-android29 \
  -DLLVM_TABLEGEN=/usr/lib/llvm-20/bin/llvm-tblgen -DLLVM_NATIVE_TOOL_DIR=/usr/lib/llvm-20/bin -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF \
  -DLLVM_BUILD_TOOLS=OFF -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF
ninja -C "$work/llvm" lldELF LLVMAArch64CodeGen LLVMAArch64AsmParser LLVMPasses LLVMIRPrinter

# The decoder needs only the headers of Zycore (libzycore-dev), which are the same everywhere.
mkdir -p "$work/include" "$work/objects"; ln -sfn "${ZYCORE_INCLUDE:-/usr/include/Zycore}" "$work/include/Zycore"
cd "$work/objects"
for f in Decoder DecoderData SharedData Register Mnemonic; do
  "$bin/$target-clang" -c -O2 -fPIC -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD -I"$zydis/include" -I"$zydis/src" -I"$work/include" "$zydis/src/$f.c"
done
for f in elf_image cfg contracts special lift emit install shared main; do echo $f; done | xargs -P "$(nproc)" -I{} "$bin/$target-clang++" -c -std=c++20 -O2 -fPIC -Wall -Wextra -Werror \
  -fvisibility=hidden -DMONARCH_INSTALL -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD -isystem "$zydis/include" -isystem "$work/include" -isystem "$work/llvm/include" -isystem "$llvm/llvm/include" \
  -isystem "$llvm/lld/include" "$root/compiler/{}.cpp"
echo '{ global: monarch_translate; local: *; };' > names
mv main.o "$work"  # for tests/android/install.sh
"$bin/$target-clang++" -shared -static-libstdc++ ./*.o -o "$out" -Wl,--start-group "$work"/llvm/lib/*.a -Wl,--end-group \
  -Wl,--version-script=names -Wl,--gc-sections -Wl,-z,max-page-size=16384 -Wl,--no-undefined -Wl,-s -llog -lm -ldl
echo "$(basename "$out"): $(du -m "$out" | cut -f1) MB"
