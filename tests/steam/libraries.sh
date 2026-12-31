#!/bin/sh
# A game with a library that nobody brought: it is loaded, checked, and brings what it needs itself.
# Usage: libraries.sh <work dir>. With NETWORK=1 also from Ubuntu's server, with the list of the app.
set -eu
here=$(cd "$(dirname "$0")" && pwd); steam=$here/../../steam; mkdir -p "$1"; cd "$1"; rm -rf game server root to have pack list ./*.txt; mkdir -p game server root/tmp have
"${CXX:-clang++-20}" -std=c++20 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror "$here/libraries.cpp" "$steam/libraries.cpp" "$steam/archive.cpp" "$steam/sha256.cpp" -lz -o libraries
fail() { echo "$1"; cat said.txt; exit 1; }

# The game needs one, that needs two of another package. The plugin needs three. Nobody has four.
lib() { echo "int $1(void) { return $2; }" | gcc -shared -fPIC -x c - -Wl,-soname,"$1.so.1" -o "$3" ; }
lib libthree 3 three.so; lib libfour 4 four.so; lib libtwo 2 two.so
echo 'int libtwo(void); int libone(void) { return libtwo(); }' | gcc -shared -fPIC -x c - -x none -Wl,-soname,libone.so.1 two.so -o one.so
echo 'int libone(void); int main(void) { return libone(); }' | gcc -x c - -x none one.so -Wl,-rpath-link,. -Wl,--allow-shlib-undefined -o game/game
echo 'int libthree(void); int plugin(void) { return libthree(); }' | gcc -shared -fPIC -x c - -x none three.so -o game/plugin.so
package() {  # <package> <library file> <name>: as in Ubuntu the name is a link
  rm -rf pack; mkdir -p pack/usr/lib/x86_64-linux-gnu; cp "$2" "pack/usr/lib/x86_64-linux-gnu/$3.2.3"; ln -s "$3.2.3" "pack/usr/lib/x86_64-linux-gnu/$3"
  tar -C pack -cJf data.tar.xz ./usr; echo 2.0 > debian-binary; rm -f "server/$1.deb"; ar rc "server/$1.deb" debian-binary data.tar.xz
  echo "main/$1.deb $(stat -c %s "server/$1.deb") $(sha256sum < "server/$1.deb" | cut -c1-64)" >> list
}
echo '# a list' > list; package one one.so libone.so.1; package two two.so libtwo.so.1; package three three.so libthree.so.1
printf '\nlibone.so.1 0\nlibtwo.so.1 1\nlibthree.so.1 2\n' >> list
touch have/libc.so.6 server/two.deb.cut  # the first connection for this one breaks
run() { wanted=$1; shift; ./libraries list server root to have "$wanted" "$@" > said.txt 2>&1; }

run '' game/game game/plugin.so || fail "it did not work"
[ "$(grep -c '^loaded' said.txt)" = 2 ] && [ "$(grep -c '^asked' said.txt)" = 3 ] && [ "$(ls to | tr '\n' ' ')" = "libone.so.1 libtwo.so.1 " ] || fail "other libraries than expected"
[ ! -e root/tmp/monarch-library ] || fail "something was left"
code=0; LD_LIBRARY_PATH=to ./game/game || code=$?; [ $code = 2 ] || fail "the game does not start with them"
run '' game/game game/plugin.so && ! grep -q . said.txt || fail "they were loaded again"
run libthree.so.1,libfour.so.1 game/game game/plugin.so && [ "$(grep '^loaded' said.txt)" = "loaded libthree.so.1" ] || fail "what the plugin looked for was not loaded"

rm -r to; printf x | dd of=server/two.deb bs=1 seek=700 conv=notrunc 2> /dev/null
if run '' game/game; then fail "a changed package was taken"; fi
grep -q 'failed: main/two.deb is damaged' said.txt && [ ! -e to/libtwo.so.1 ] || fail "not refused as expected"
rm server/two.deb; if run '' game/game; then fail "nothing said that the server has no such file"; fi
gcc -shared -fPIC -x c /dev/null -x none -Wl,--no-as-needed four.so -o game/other.so
run '' game/other.so && [ "$(cat said.txt)" = "unknown libfour.so.1" ] || fail "a library that nobody has was not named"
head -c 3000 game/game > game/half; run '' game/half || fail "a broken file ended the search"
if [ -n "${NETWORK:-}" ]; then
  mkdir -p net; url=$(grep -m1 '/libogg0_' "$steam/libraries.txt" | cut -d' ' -f1)
  curl -fsS "https://archive.ubuntu.com/ubuntu/pool/$url" -o "net/$(basename "$url")"
  gcc -shared -fPIC -x c /dev/null -Wl,-soname,libogg.so.0 -o ogg.so; gcc -shared -fPIC -x c /dev/null -x none -Wl,--no-as-needed ogg.so -o game/net.so
  ./libraries "$steam/libraries.txt" net root to have '' game/net.so > said.txt 2>&1 && nm -D to/libogg.so.0 | grep -q ogg_page_version || fail "Ubuntu's package does not work"
  echo "libraries: also with a package from Ubuntu"
fi
echo "libraries: loads what a game lacks and nothing else, refuses damaged packages"
