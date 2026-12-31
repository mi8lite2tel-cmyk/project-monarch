#!/bin/sh
# Puts one recompiled game into an Android app.
# Usage: ANDROID_NDK=<folder> KEYSTORE=<file> build.sh <game folder> <app.apk>
# The game folder holds:
#   start     what to run (see startGame in main.cpp)
#   root/     the x86-64 program and its libraries, where a Linux system has them
#   modules/  what tools/recompile.py made of them
# and whatever else the game needs. With TRANSLATOR=<libmonarchc.so> (translator.sh) the app
# makes modules/ on the phone when it starts for the first time, of what `start` names. The keystore, password "android", is made if
# it does not exist. Android only updates an app that is signed with the same one.
# UPDATES=<https://.../> is where the app looks for newer versions of itself, made by publish.sh. Without it, nowhere.
# MONARCH_LOG_URL=<https://...> is the server that takes logs (logserver/). Without it players pass them on with other apps.
# GPU_DRIVER=<libmonarch-gpu.so> (gpu/build.sh) is a video driver that the games use instead of the one of the phone.
# PACKAGE and LABEL are the names of the app for Android and for the player.
# LOW=1 keeps the addresses free that programs without -pie need (low/). Android offers that only to debuggable apps.
# Needs ImageMagick with DejaVu Sans, a JDK, dalvik-exchange, libandroid-23-java, aapt, zipalign, apksigner and android-framework-res, all packages of Ubuntu.
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$here/..
game=$(realpath "$1"); apk=$(realpath "$2"); keys=$(realpath "${KEYSTORE:?}")
cxx=$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android30-clang++)
work=$(mktemp -d); trap 'rm -r "$work"' EXIT
[ -e "$keys" ] || keytool -genkeypair -keystore "$keys" -storepass android -alias monarch -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Project Monarch"

mkdir -p "$work/apk/lib/arm64-v8a" "$work/apk/assets/game" "$work/res/mipmap"
"$here/keyboard.py" "$work/apk/assets/game"
"$here/controls.py" "$work/apk/assets/game"
CXX=$cxx "$root/host/build.sh" "$work/apk/lib/arm64-v8a/libmonarch-host.so"
set -- "$here"/*.cpp "$root"/steam/*.cpp "$root"/compiler/busy.cpp "$root"/runtime/*.cpp "$root"/host/paths.cpp "$root"/host/systemv.cpp "$root"/host/connections.cpp "$root"/bridge/x11/*.cpp "$root"/bridge/sound/host.cpp "$root"/bridge/gamepad/gamepad.cpp
xml=${VULKAN_XML:-/usr/share/vulkan/registry/vk.xml}
if [ -e "$xml" ]; then
  "$root/bridge/vulkan/generate.py" "$xml" "$work"
  mkdir "$work/include"; ln -s "${VULKAN_INCLUDE:-/usr/include}"/vulkan "${VULKAN_INCLUDE:-/usr/include}"/vk_video "$work/include"
  set -- "$@" -DMONARCH_VULKAN "$root"/bridge/vulkan/*.cpp -I"$work" -I"$work/include"
fi
# The number grows with every commit; the "+" stands for changes that are in none.
number=$(git -C "$root" rev-list --count HEAD 2> /dev/null || echo 1)
build="$number ($(git -C "$root" describe --always --dirty=+ 2> /dev/null || echo unknown))"
# -z global: the recompiled files find the runtime although nothing in them names this library.
"$cxx" -shared -fPIC -std=c++20 -O2 -Wall -Wextra -Werror -DMONARCH_BUILD="\"$build\"" "$@" -o "$work/apk/lib/arm64-v8a/libmonarch.so" \
  -static-libstdc++ -Wl,-z,global -Wl,-z,max-page-size=16384 -Wl,--no-undefined -Wl,-s -landroid -llog -ldl -lz
echo '{ global: ANativeActivity_onCreate; local: *; };' > "$work/shown"
"$cxx" -shared -fPIC -std=c++20 -O2 -Wall -Wextra -Werror -DMONARCH_BUILD="\"$number\"" "$here/start/start.cpp" "$here/web.cpp" "$here/progress.cpp" "$root"/update/*.cpp "$root/steam/sha256.cpp" \
  -o "$work/apk/lib/arm64-v8a/libmonarch-start.so" -static-libstdc++ -Wl,--version-script,"$work/shown" -Wl,-z,max-page-size=16384 -Wl,--no-undefined -Wl,-s -landroid -llog -ldl -lz
# Where the app looks for newer versions of itself, and the key of those that it takes: its own.
if [ -n "${UPDATES:-}" ]; then
  { echo "$UPDATES"; keytool -exportcert -rfc -keystore "$keys" -storepass android -alias monarch 2> /dev/null | openssl x509 -noout -modulus | sed 's/^Modulus=//'; } > "$work/apk/assets/update"
fi
[ -z "${GPU_DRIVER:-}" ] || cp "$GPU_DRIVER" "$work/apk/lib/arm64-v8a/libmonarch-gpu.so"
[ -z "${GPU_DRIVER:-}" ] || cp "$GPU_DRIVER.licenses.txt" "$work/apk/assets/gpu-licenses.txt"
[ -z "${MONARCH_LOG_URL:-}" ] || echo "$MONARCH_LOG_URL" > "$work/apk/assets/logs"

if [ -n "${TRANSLATOR:-}" ]; then
  cp "$TRANSLATOR" "$work/apk/lib/arm64-v8a/libmonarchc.so"
  cp "$ANDROID_NDK"/toolchains/llvm/prebuilt/*/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a "$game/builtins.a"
  unused='modules/*.so'
else
  unused='*.misaligned'
fi
(cd "$game" && find . -type f ! -path './modules/*.contracts' ! -name '*.log' ! -path "./$unused" | sed 's|^\./||' | sort) > "$work/names"
(cd "$game" && xargs -d '\n' cp -L --parents -t "$work/apk/assets/game" < "$work/names")
(cd "$game" && { xargs -d '\n' sha256sum < "$work/names"; [ -z "${TRANSLATOR:-}" ] || sha256sum < "$TRANSLATOR"; } | sha256sum | cut -c1-32; grep -vx start "$work/names" || true) > "$work/apk/assets/game/files"

debuggable=false
if [ -n "${LOW:-}" ]; then
  "$cxx" -shared -fPIC -std=c++20 -O2 -Wall -Wextra -Werror "$here/low/low.cpp" -o "$work/apk/lib/arm64-v8a/libmonarch-low.so" -nostdlib++ -Wl,-z,max-page-size=16384 -Wl,-s
  cp "$here/low/wrap.sh" "$work/apk/lib/arm64-v8a/"
  debuggable=true
fi

mkdir "$work/classes"
javac -nowarn --release 8 -classpath "${ANDROID_JAR:-/usr/lib/android-sdk/platforms/android-23/android.jar}" -d "$work/classes" "$here"/java/org/projectmonarch/*.java 2> "$work/javac.txt" || { cat "$work/javac.txt"; exit 1; }
(cd "$work/classes" && dalvik-exchange --dex --min-sdk-version=26 --output="$work/apk/classes.dex" org/projectmonarch/*.class)

cp "$root/assets/icon.png" "$work/res/mipmap/icon.png"
sed "s|versionCode=\"1\"|versionCode=\"$number\"|; s|package=\"[^\"]*\"|package=\"${PACKAGE:-org.projectmonarch.game}\"|; s|authorities=\"[^\"]*\"|authorities=\"${PACKAGE:-org.projectmonarch.game}.log\"|; s|label=\"[^\"]*\"|label=\"${LABEL:-Monarch}\"|; s|debuggable=\"false\"|debuggable=\"$debuggable\"|" "$here/AndroidManifest.xml" > "$work/AndroidManifest.xml"
aapt package -f -M "$work/AndroidManifest.xml" -S "$work/res" -I "${ANDROID_JAR:-/usr/share/android-framework-res/framework-res.apk}" -F "$work/app.zip"
(cd "$work/apk" && zip -qr ../app.zip lib assets classes.dex)
rm -f "$apk"; zipalign -p 4 "$work/app.zip" "$apk"
apksigner sign --ks "$keys" --ks-pass pass:android --min-sdk-version 30 "$apk"
echo "$(basename "$apk"), build $build: $(du -m "$apk" | cut -f1) MB, $(wc -l < "$work/names") files of the game"
