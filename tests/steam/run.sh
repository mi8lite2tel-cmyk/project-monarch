#!/bin/sh
# Packages with the odd things that Steam's have, and what must not get through. Usage: run.sh <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1"; cd "$1"; rm -rf ./out ./*.zip ./deb ./p.deb
"${CXX:-clang++-20}" -std=c++20 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror "$here/archive.cpp" "$here"/../../steam/archive.cpp "$here"/../../steam/sha256.cpp -lz -o archive
python3 - <<'END'
import zipfile
def make(name, *entries):
    with zipfile.ZipFile(name, 'w') as z:
        for path, content, method, kind in entries:
            i = zipfile.ZipInfo(path); i.filename = path; i.compress_type = method; i.external_attr = kind << 28
            z.writestr(i, content)
packed, plain, link = zipfile.ZIP_DEFLATED, zipfile.ZIP_STORED, 10
big = bytes(range(256)) * 5000
make('good.zip', ('bin\\tool', b'\x7fELF' + big, packed, 8), ('bin\\libs\\libx.so', b'libx.so.1', plain, link), ('bin/script', b'#!/bin/sh\n', plain, 0),
     ('empty', b'', packed, 0), ('text.txt', b'text', packed, 0), ('folder\\', b'', plain, 4), ('bin\\libs\\liby.so', b'../' * 40 + b'y', packed, link))
make('outside.zip', ('a\\..\\..\\evil', b'x', plain, 0))
make('absolute.zip', ('/evil', b'x', plain, 0))
data = bytearray(open('good.zip', 'rb').read())
data[2000] ^= 1
open('damaged.zip', 'wb').write(data)
open('cut.zip', 'wb').write(open('good.zip', 'rb').read()[:3000])
END
fail() { echo "$1"; exit 1; }
./archive unzip good.zip out/a
./archive unzip good.zip out/a  # an update: everything is there already
[ "$(stat -c %a out/a/bin/tool out/a/bin/script out/a/text.txt | tr '\n' ' ')" = "700 700 600 " ] || fail "programs are not marked"
[ "$(readlink out/a/bin/libs/libx.so)" = libx.so.1 ] && [ "$(readlink out/a/bin/libs/liby.so | wc -c)" = 122 ] || fail "links are wrong"
[ "$(stat -c %s out/a/bin/tool out/a/empty | tr '\n' ' ')" = "1280004 0 " ] && [ -d out/a/folder ] || fail "files are wrong"
for bad in outside absolute damaged cut; do if ./archive unzip $bad.zip out/b > bad.txt; then fail "$bad.zip was unpacked"; fi; done
[ ! -e out/evil ] && [ ! -e evil ] || fail "a file got outside"
for size in 0 55 56 63 64 65 100000; do head -c $size /dev/urandom > piece; [ "$(./archive sha256 piece)" = "$(sha256sum < piece | cut -c1-64)" ] || fail "sha256 of $size bytes"; done
mkdir -p deb; echo control > deb/control.tar.xz; printf 2.0 > deb/debian-binary; head -c 1001 /dev/urandom > deb/data.tar.xz
(cd deb && ar rc ../p.deb debian-binary control.tar.xz data.tar.xz); ./archive data p.deb | cmp - deb/data.tar.xz
head -c 500 p.deb > cut.deb; ./archive data cut.deb > /dev/null && fail "a broken package was read"
"${CXX:-clang++-20}" -std=c++20 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror "$here/tool.cpp" "$here"/../../steam/tool.cpp "$here"/../../steam/archive.cpp -lz -o tool
rm -rf ./client; ./tool client || fail "Monarch does not get into the settings"
[ "$(client/home/steam/client/compatibilitytools.d/monarch/run waitforexitandrun printf '%s,' 'a b' c)" = "a b,c," ] || fail "the tool does not start the game"
[ "$(stat -c %a client/home/steam/client/config/config.vdf)" = 600 ] || fail "others may read the settings"
if [ -n "${JAVA_HOME:-}" ]; then "$here/web.sh" web; fi
echo "steam: packages are unpacked, damaged and dangerous ones are not, Monarch starts the games"
