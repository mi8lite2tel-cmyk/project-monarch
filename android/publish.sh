#!/bin/sh
# Makes the files of an update (update/) from an app: what a server has to offer for it.
# Usage: KEYSTORE=<file> publish.sh <app.apk> <output folder>
# The keystore is the one the app is signed with: the app takes updates from nobody else.
set -eu
apk=$(realpath "$1"); keys=$(realpath "${KEYSTORE:?}"); mkdir -p "$2"; out=$(realpath "$2")
work=$(mktemp -d); trap 'rm -r "$work"' EXIT
mkdir "$work/apk"; unzip -q "$apk" 'assets/game/*' 'lib/*' -d "$work/apk"
info=$(aapt dump badging "$apk" | head -n 1)
value() { echo "$info" | sed "s/.* $1='\([^']*\)'.*/\1/"; }
{
  printf 'monarch 1\npackage %s\nloader 1\nbuild %s\n' "$(value name)" "$(value versionCode)"
  # Android runs the other programs of an app only from the APK.
  (cd "$work/apk" && find assets/game lib/arm64-v8a/libmonarch.so lib/arm64-v8a/libmonarchc.so -type f 2> /dev/null | LC_ALL=C sort) | while read -r f; do
    sum=$(sha256sum < "$work/apk/$f" | cut -d' ' -f1)
    [ -e "$out/$sum.gz" ] || gzip -9nc "$work/apk/$f" > "$out/$sum.gz"
    echo "$sum $(stat -c %s "$work/apk/$f") $(echo "$f" | sed 's|^assets/||; s|^lib/arm64-v8a/|lib/|')"
  done
} > "$work/list"
keytool -importkeystore -srckeystore "$keys" -srcstorepass android -destkeystore "$work/key.p12" -deststoretype PKCS12 -deststorepass android 2> /dev/null
openssl pkcs12 -in "$work/key.p12" -passin pass:android -nodes -nocerts -out "$work/key.pem" 2> /dev/null
signature=$(openssl dgst -sha256 -sign "$work/key.pem" "$work/list" | od -An -v -tx1 | tr -d ' \n')
{ cat "$work/list"; echo "signature $signature"; } > "$out/update.txt"
echo "update.txt: build $(value versionCode), $(grep -c . "$work/list") lines"
