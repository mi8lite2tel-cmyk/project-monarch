#!/bin/sh
# Makes the Android app with the Steam client and what its games for x86-64 need from a Linux system:
# the C library and the libraries of X11, translated already. The games themselves the phone translates.
# Needs what build.sh needs, and the x86-64 packages libx11-6 libxcursor1 libxi6 libxinerama1 libxrandr2
# libxss1 libxxf86vm1 libxkbcommon0 libx11-data libstdc++6. For Vulkan its headers with vk.xml.
# Usage: ANDROID_NDK=<folder> KEYSTORE=<file> MONARCHC=<monarchc of this computer> steam.sh <libmonarchc.so> <work dir> <app.apk>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
TRANSLATOR=$(realpath "$1"); export TRANSLATOR; mkdir -p "$2"; work=$(realpath "$2"); apk=$(realpath "$3")
game=$work/game; places=/lib/x86_64-linux-gnu
rm -rf "$game/root" "$game/ready"; mkdir -p "$game/root/lib64" "$game/root$places" "$game/modules" "$game/ready" "$work/all"
for name in libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libresolv.so.2 libnss_files.so.2 libnss_dns.so.2 libutil.so.1 libgcc_s.so.1 libstdc++.so.6 libX11.so.6 libX11-xcb.so.1 \
  libXext.so.6 libXcursor.so.1 libXinerama.so.1 libXi.so.6 libXfixes.so.3 libXrandr.so.2 libXrender.so.1 libXss.so.1 libXxf86vm.so.1 libxkbcommon.so.0; do
  echo "$places/$name"; ldd "$places/$name" | grep -o '/[^ ]*' || true  # some need nothing
done | sort -u > "$work/names"
while read -r f; do
  case $f in /lib64/*) cp -L "$f" "$game/root/lib64/";; *) cp -L "$f" "$game/root$places/";; esac
done < "$work/names"
# Libraries read these as well. Without the tables of libX11 a window of SDL has no letters and takes no text.
tables=/usr/share/X11/locale; mkdir -p "$game/root/etc" "$game/root$tables"
for name in locale.alias locale.dir compose.dir C en_US.UTF-8 iso8859-1; do cp -rL "$tables/$name" "$game/root$tables/"; done
echo 'hosts: files dns' > "$game/root/etc/nsswitch.conf"
"$here/../bridge/build-guest.sh" "$game/modules"
"${MONARCHC:?}" --install "$work/all" --root "$game/root" --target aarch64-linux-android30 "$game/root$places"/*.so* "$game"/modules/bridge/*.so* \
  --builtins "$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a)" | tail -1
cp "$work"/all/*.so "$work"/all/*.contracts "$game/ready/"
cp "$here/../steam/libraries.txt" "$game/libraries.txt"
printf 'height 720\nsteam\n' > "$game/start"
export PACKAGE="${PACKAGE:-org.projectmonarch.steam}" LABEL="${LABEL:-Monarch Steam}"
LOW=1 "$here/build.sh" "$game" "$apk"
