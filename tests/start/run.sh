#!/bin/sh
# The start of the app (android/start) in the stand-in for the phone: it loads a newer version, starts it,
# and goes back if that does not work. Usage: ANDROID_NDK=<folder> run.sh <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1"; cd "$1"; work=$PWD
rm -rf data server assets lib; mkdir -p data server assets/game versions
"$here/../app/build-phone.sh" phone "$here/web.cpp"
for v in 73 74 75 76; do
  aarch64-linux-gnu-g++ -std=c++20 -shared -fPIC -static-libstdc++ -DVERSION="\"$v\"" -DFAILS=$((v == 75)) -include "$here/../app/ndk_on_linux.h" \
    -idirafter "$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/sysroot/usr/include)" "$here/version.cpp" -o versions/$v.so 2> errors.txt || { cat errors.txt; exit 1; }
done
cp versions/73.so lib/libmonarch.so; echo 73 > assets/game/files
[ -e key.pem ] || openssl genrsa -out key.pem 2048 2> /dev/null
{ echo "$work/server/"; openssl rsa -in key.pem -noout -modulus | sed 's/^Modulus=//'; } > assets/update

offer() {  # <version>
  echo "$1" > files
  { printf 'monarch 1\npackage org.example.app\nloader 1\nbuild %s\n' "$1"
    for f in "files game/files" "versions/$1.so lib/libmonarch.so"; do
      set -- $f; sum=$(sha256sum < "$1" | cut -d' ' -f1); gzip -nc "$1" > "server/$sum.gz"; echo "$sum $(stat -c %s "$1") $2"
    done; } > list
  { cat list; printf 'signature '; openssl dgst -sha256 -sign key.pem list | od -An -v -tx1 | tr -d ' \n'; echo; } > server/update.txt
}
run() {  # <what it should say> [<name of the process>]
  "${QEMU:-qemu-aarch64-static}" -0 "${2:-org.example.app}" -L "${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" ./phone "$work/assets" "$work/data" 320 144 > said.txt 2>&1 & phone=$!
  for try in $(seq 60); do grep -q "$1" said.txt && break; sleep 0.1; done
  sleep "${WAIT:-0}"; kill -KILL $phone 2> /dev/null || true; wait $phone 2> /dev/null || true
  grep -q "$1" said.txt || { echo "never said: $1"; cat said.txt; exit 1; }
}
never() { if grep -q "$1" said.txt; then echo "said: $1"; cat said.txt; exit 1; fi; }

run 'version 73 runs, files , no update.txt'
offer 74; run 'version 74 runs, files 74, a newer version was loaded'
never 'version 73'
grep -q 'Updating Monarch\|loads .*gz' said.txt
run 'version 74 runs, files 74, there is no newer version'; never 'loads .*gz'
run 'version 74 runs, files 74, $' org.example.app:game; never loads
offer 75; echo 4 > server/slow
WAIT=3 run 'version 74 runs, files 74, the server did not answer in time'; grep -q 'loads update.txt' said.txt; never 'loads .*gz'
rm server/slow
run 'version 75 runs'; run 'version 75 runs'; run 'version 75 runs'  # it breaks off each time
run 'version 73 runs, files , there is no newer version'
offer 76; sum=$(sed -n 's/ .*libmonarch.so$//p' list); mv "server/$sum.gz" away
run "version 73 runs, files , no $sum.gz"
mv away "server/$sum.gz"; run 'version 76 runs, files 76, a newer version was loaded'
run resumed
echo "start: loads a newer version, waits no longer than it should and goes back from a broken one"
