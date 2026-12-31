#!/bin/sh
# Builds monarchc as a library for Android, so that an app can translate games by itself.
# Usage: ANDROID_NDK=<folder> translator.sh <LLVM source> <Zydis source> <TPDE folder> <work dir> <libmonarchc.so>
# The TPDE folder is one where tools/tpde.sh has been: the tables it made there are used here.
# Take LLVM in the version of the installed llvm-20-dev: its llvm-tblgen is used here. LLVM
# needs an hour on four cores, once: it stays in the work dir. Needs cmake and ninja too.
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$here/..
llvm=$(realpath "$1"); zydis=$(realpath "$2"); tpde=$(realpath "$3"); mkdir -p "$4"; work=$(realpath "$4"); out=$(realpath "$5")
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
headers="-isystem $work/llvm/include -isystem $llvm/llvm/include -isystem $llvm/lld/include -isystem $tpde/src/tpde-llvm/include"
for f in classify encode; do "$bin/$target-clang" -c -std=c11 -O2 -fPIC -I"$tpde/build/tpde/deps/disarm/include" "$tpde/src/deps/disarm/$f.c" -o "disarm-$f.o"; done
cd "$tpde/src"
for f in tpde/src/*.cpp tpde/src/util/*.cpp tpde/src/arm64/*.cpp tpde-llvm/src/LLVMAdaptor.cpp tpde-llvm/src/LLVMCompiler.cpp tpde-llvm/src/JITMapper.cpp tpde-llvm/src/arm64/*.cpp; do echo "$f"; done | xargs -P "$(nproc)" -I{} sh -c '
  "$0" -c -std=c++20 -O2 -fPIC -fno-rtti -fno-exceptions -fvisibility=hidden -DNDEBUG -DTPDE_ARCH_AARCH64 -DTPDE_LLVM_ARM64 -Itpde/include -Itpde-llvm/src -Ideps/disarm -Ideps/fadec \
    -I../build/tpde-llvm -I../build/tpde/deps/disarm/include -I../build/tpde/deps/fadec/include '"$headers"' "$1" -o "$2/tpde-$(basename "$1" .cpp).o"' "$bin/$target-clang++" {} "$work/objects"
cd "$work/objects"
version=$(cd "$root" && cat compiler/elf_image.* compiler/cfg.* compiler/contracts.* compiler/special.* compiler/lift.* compiler/saved.* compiler/parallel.* compiler/emit.* compiler/draft.* compiler/tpde.patch runtime/file_hash.h runtime/guest_state.h "$here/translator.sh" | sha256sum | cut -c1-16)
for f in elf_image cfg contracts special lift saved parallel emit draft busy install shared main; do echo $f; done | xargs -P "$(nproc)" -I{} "$bin/$target-clang++" -c -std=c++20 -O2 -fPIC -fno-rtti -Wall -Wextra -Werror \
  -DMONARCH_TRANSLATION="\"$version\"" -fvisibility=hidden -DMONARCH_INSTALL -DMONARCH_DRAFT -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD -isystem "$zydis/include" -isystem "$work/include" $headers "$root/compiler/{}.cpp"
echo '{ global: monarch_translate; monarch_translate_piece; local: *; };' > names
mv main.o "$work"  # for tests/android/install.sh
"$bin/$target-clang++" -shared -static-libstdc++ ./*.o -o "$out" -Wl,--start-group "$work"/llvm/lib/*.a -Wl,--end-group \
  -Wl,--version-script=names -Wl,--gc-sections -Wl,-z,max-page-size=16384 -Wl,--no-undefined -Wl,-s -llog -lm -ldl
echo "$(basename "$out"): $(du -m "$out" | cut -f1) MB"
