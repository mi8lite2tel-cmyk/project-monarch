#!/bin/sh
# Makes an Android app out of the x86-64 version of OpenTTD.
# Needs the packages openttd, openttd-opengfx and openttd-opensfx, and what build.sh needs.
# Usage: ANDROID_NDK=<folder> KEYSTORE=<file> openttd.sh <monarchc> <work dir> <app.apk>
# With the libmonarchc.so of translator.sh for <monarchc> the phone translates the game. If
# MONARCHC=<monarchc of this computer> is set too, the libraries come ready with the app.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); mkdir -p "$2"; work=$(realpath "$2"); apk=$(realpath "$3")
program=${OPENTTD:-/usr/games/openttd}; data=${OPENTTD_DATA:-/usr/share/games/openttd}
game=$work/game

mkdir -p "$game/root/usr/games" "$game/root/usr/share/games" "$game/modules"
cp "$program" "$game/root/usr/games/openttd"
[ -e "$game/root/usr/share/games/openttd" ] || cp -rL "$data" "$game/root/usr/share/games/openttd"
for f in $(ldd "$program" | grep -o '/[^ ]*' | sort -u); do
  case $f in
    /lib64/*) mkdir -p "$game/root/lib64"; cp -L "$f" "$game/root/lib64/";;
    *) mkdir -p "$game/root/lib/x86_64-linux-gnu"; cp -L "$f" "$game/root/lib/x86_64-linux-gnu/";;
  esac
done
VULKAN_XML=none "$here/../bridge/build-guest.sh" "$game/modules"
case $monarchc in
  *.so)
    export TRANSLATOR="$monarchc"
    if [ -n "${MONARCHC:-}" ]; then
      mkdir -p "$work/all" "$game/ready"; rm -f "$game"/ready/*
      for f in "$game"/modules/*.misaligned; do [ ! -e "$f" ] || cp "$f" "$work/all/"; done
      "$MONARCHC" --install "$work/all" --root "$game/root" --target aarch64-linux-android30 "$program" "$game/modules/bridge/libasound.so.2" \
        --builtins "$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a)" | tail -1
      own=$("$MONARCHC" "$program" --print-hash)
      for f in "$work"/all/*.so "$work"/all/*.contracts; do case $f in *"/$own".*) ;; *) cp "$f" "$game/ready/";; esac; done
    fi;;
  *) "$here/../tools/recompile.py" "$monarchc" "$game/modules" "$program" "$game/modules/bridge/libasound.so.2";;
esac
# Larger buttons, and one finger moves the map.
printf '[misc]\ngui_scale = 200\n[gui]\nscroll_mode = 3\n' > "$game/openttd.cfg"
cat > "$game/start" <<END
once openttd.cfg .config/openttd/openttd.cfg
height 720
set SDL_VIDEODRIVER=x11
set SDL_AUDIODRIVER=alsa
run {game}/root/usr/games/openttd
with -v
with sdl
with -s
with sdl
with -m
with null
with -r
with {width}x{height}
END
[ -z "${TRANSLATOR:-}" ] || printf 'translate {game}/%s\n' root/usr/games/openttd modules/bridge/libasound.so.2 >> "$game/start"
"$here/build.sh" "$game" "$apk"
