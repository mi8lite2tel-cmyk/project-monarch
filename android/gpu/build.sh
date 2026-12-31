#!/bin/sh
# Builds the video driver that the app brings along: Turnip of Mesa, for phones with an Adreno 6xx or 7xx.
# Usage: ANDROID_NDK=<folder> build.sh <source of Mesa 26.0.3> <work dir> <libmonarch-gpu.so>
# Needs meson 1.4 or newer, ninja, bison, flex, glslang-tools and Python with mako, packaging and yaml.
set -eu
here=$(cd "$(dirname "$0")" && pwd); mesa=$(realpath "$1"); mkdir -p "$2"; work=$(realpath "$2"); out=$(realpath "$3")
bin=$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/bin)
"$bin/aarch64-linux-android30-clang" -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror -c "$here/private.c" -o "$work/private.o"
cat > "$work/phone.ini" <<END2
[binaries]
ar = '$bin/llvm-ar'
c = ['$bin/aarch64-linux-android30-clang']
cpp = ['$bin/aarch64-linux-android30-clang++', '-fno-exceptions', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '--start-no-unused-arguments', '-static-libstdc++', '--end-no-unused-arguments']
c_ld = 'lld'
cpp_ld = 'lld'
strip = '$bin/llvm-strip'
pkg-config = '/bin/false'
[built-in options]
c_link_args = ['$work/private.o', '-Wl,-z,max-page-size=16384']
cpp_link_args = ['$work/private.o', '-Wl,-z,max-page-size=16384']
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
END2
[ -e "$work/mesa/build.ninja" ] || meson setup "$work/mesa" "$mesa" --cross-file "$work/phone.ini" --wrap-mode=default --buildtype=release -Dplatforms=android -Dplatform-sdk-version=30 -Dandroid-stub=true \
  -Dandroid-libbacktrace=disabled -Degl=disabled -Dgallium-drivers= -Dvulkan-drivers=freedreno -Dfreedreno-kmds=kgsl > "$work/setup.txt" 2>&1 || { tail "$work/setup.txt"; exit 1; }
rm -f "$work/mesa/src/freedreno/vulkan/libvulkan_freedreno.so"  # ninja does not know private.o
ninja -C "$work/mesa" src/freedreno/vulkan/libvulkan_freedreno.so > "$work/build.txt" 2>&1 || { tail "$work/build.txt"; exit 1; }
"$bin/llvm-strip" -o "$out" "$work/mesa/src/freedreno/vulkan/libvulkan_freedreno.so"
# An app may only load these. Everything else belongs to the system. And they must have what the driver wants of them.
"$bin/llvm-readelf" -d "$out" | sed -n 's/.*(NEEDED).*\[lib\(.*\)\.so\]/\1/p' > "$work/needed"
if grep -vxE 'log|nativewindow|sync|m|z|dl|c' "$work/needed"; then echo "apps may not load these"; exit 1; fi
for name in $(cat "$work/needed"); do
  "$bin/llvm-nm" -D --defined-only "$bin/../sysroot/usr/lib/aarch64-linux-android/30/lib$name.so"
done | sed 's/@.*//' | awk '{ print $NF }' | sort -u > "$work/offered"
"$bin/llvm-nm" -D --undefined-only "$out" | sed 's/@.*//' | awk '$1 == "U" { print $2 }' | sort -u | comm -23 - "$work/offered" > "$work/missing"
[ ! -s "$work/missing" ] || { echo "Android does not promise apps:" $(cat "$work/missing"); exit 1; }
# Without this number the driver refuses to start.
"$bin/llvm-readelf" -n "$out" | grep -q 'Build ID' || { echo "it has no build ID"; exit 1; }
# Who wrote it and on what terms: the comments at the start of the files that went into it.
ninja -C "$work/mesa" -t deps | sed -n 's/^    //p' | sort -u | "$here/licenses.py" "$mesa" "$work/mesa" > "$out.licenses.txt"
echo "$(basename "$out"): $(du -k "$out" | cut -f1) KB"
