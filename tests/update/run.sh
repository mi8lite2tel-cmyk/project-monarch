#!/bin/sh
# Usage: run.sh <work dir>. Needs openssl.
set -eu
here=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1"; cd "$1"; rm -rf server; mkdir server
"${CXX:-clang++-20}" -std=c++20 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror "$here/test.cpp" "$here"/../../update/*.cpp "$here/../../steam/sha256.cpp" -o test -lz
for name in key other; do
  openssl genrsa -out $name.pem 2048 2> /dev/null
  openssl rsa -in $name.pem -noout -modulus | sed 's/^Modulus=//' > $name.txt
done
# list <name> <build> <loader> [<another line>]
list() {
  { printf 'monarch 1\npackage org.example.app\nloader %s\nbuild %s\n' "$3" "$2"
    offer game/files 74; offer game/same "the same in all of them"; offer lib/libmonarch.so "build $2"
    [ -z "${4:-}" ] || echo "$4"; } > text
  { cat text; printf 'signature '; openssl dgst -sha256 -sign key.pem text | od -An -v -tx1 | tr -d ' \n'; echo; } > "server/$1.txt"
}
offer() { printf %s "$2" > file; sum=$(sha256sum < file | cut -d' ' -f1); gzip -c file > "server/$sum.gz"; echo "$sum $(stat -c %s file) $1"; }
none=$(printf '%064d' 0)
list 74 74 1; list 75 75 1; list loader 74 99
list outside 74 1 "$none 1 game/../../evil"; list absolute 74 1 "$none 1 /evil"; list large 74 1 "$none 99999999999 game/large"
./test .
