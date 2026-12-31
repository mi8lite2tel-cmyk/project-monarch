#!/bin/sh
# Checks the translator that android/translator.sh has built: as a program, with Android's C and
# C++ libraries, it has to make the same files as monarchc does here. Under QEMU it needs about
# twenty times as long, so small programs are the better ones.
# Usage: ANDROID_NDK=<folder> install.sh <monarchc> <work dir of translator.sh> <work dir> <x86-64 program>...
# With MORE=<address> also the same piece of the first program (tests/pieces).
set -eu
monarchc=$(realpath "$1"); built=$(realpath "$2"); mkdir -p "$3"; work=$(realpath "$3"); shift 3
ndk=$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*); builtins=$(echo "$ndk"/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a)
"$ndk/bin/aarch64-linux-android30-clang++" -static "$built/main.o" $(ls "$built"/objects/*.o | grep -v /shared.o) \
  -Wl,--start-group "$built"/llvm/lib/*.a -Wl,--end-group -Wl,--gc-sections -Wl,-s -ldl -o "$work/monarchc-android"
rm -rf "$work/here" "$work/android"
"$monarchc" --install "$work/here" --builtins "$builtins" ${MONARCH_OPTIONS:-} "$@" | tail -1
"${QEMU:-qemu-aarch64-static}" "$work/monarchc-android" --install "$work/android" --builtins "$builtins" ${MONARCH_OPTIONS:-} "$@" | tail -1
if [ -n "${MORE:-}" ]; then
  "$monarchc" --install "$work/here" --builtins "$builtins" --more "$MORE" "$1"
  "${QEMU:-qemu-aarch64-static}" "$work/monarchc-android" --install "$work/android" --builtins "$builtins" --more "$MORE" "$1"
fi
rm "$work/here/compiler" "$work/android/compiler"
# Only the linkers sign with different names.
for f in "$work"/here/*.so "$work"/android/*.so; do aarch64-linux-gnu-objcopy --remove-section .comment "$f"; done
diff -r "$work/here" "$work/android"
echo "translator for Android: makes the same $(ls "$work"/here/*.so | wc -l) files"
