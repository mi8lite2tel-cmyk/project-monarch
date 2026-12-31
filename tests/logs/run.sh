#!/bin/sh
# Logs of games that break off go to a server (android/logs.cpp), in a Java of the computer: android.java
# stands for what the app uses of Android. Usage: JAVA_HOME=<folder of a JDK> ANDROID_NDK=<folder> run.sh <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$here/../..; mkdir -p "$1"; cd "$1"; rm -rf java classes include data server ends
mkdir -p java include classes server data/assets data/game
ln -s "$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/sysroot/usr/include)/android" include/android
# One file with all of the classes, because they are so short.
awk '/^\/\/ file /{f="java/" $3; p=f; sub("/[^/]*$", "", p); system("mkdir -p " p); next} f{print > f}' "$here/android.java"
"${JAVA_HOME:?}/bin/javac" -d classes $(find java -name '*.java') "$root/android/java/org/projectmonarch/Choice.java"
"${CXX:-clang++-20}" -std=c++20 -O1 -g -Wall -Wextra -Werror -DMONARCH_SECONDS_AFTER_FAULT=2 -include "$here/../app/ndk_on_linux.h" -I"$JAVA_HOME/include" -I"$JAVA_HOME/include/linux" -idirafter include \
  "$here/logs.cpp" "$root/android/logs.cpp" "$root/android/web.cpp" -L"$JAVA_HOME/lib/server" -Wl,-rpath,"$JAVA_HOME/lib/server" -ljvm -lz -o logs
cat > server.py <<'END2'
import gzip, http.server, os
class Handler(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers['Content-Length']))
        code = int(open('answer').read())
        if self.path != '/v1/logs' or self.headers['Content-Encoding'] != 'gzip' or self.headers['User-Agent'] != 'Monarch': code = 418
        elif code == 201:
            text = gzip.decompress(body)
            if not text.startswith(b'monarch: build '): code = 400
            else: open('server/%d-%s' % (len(os.listdir('server')), self.headers['X-Monarch-Kind']), 'wb').write(text)
        answer = b'{"id":"one"}' if code == 201 else b'{"error":"no"}'
        self.send_response(code); self.send_header('Content-Length', str(len(answer))); self.end_headers(); self.wfile.write(answer)
    def log_message(self, *a): pass
server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
open('port.new', 'w').write(str(server.server_port)); os.rename('port.new', 'port')
server.serve_forever()
END2
rm -f port; python3 server.py & server=$!
trap 'kill $server' EXIT
for try in $(seq 50); do [ -s port ] && break; sleep 0.1; done
echo "http://127.0.0.1:$(cat port)/" > data/assets/logs

fail() { echo "$1"; [ ! -e data/log.txt ] || cat data/log.txt; exit 1; }
start() { mkdir -p data/game; ./logs data "$@" || fail "failed: $*"; }
arrived() {  # <how many> <kind of the last>
  [ "$(ls server | wc -l)" = "$1" ] || fail "$(ls server | wc -l) logs are there, not $1"
  [ -e "server/$(($1 - 1))-$2" ] || fail "log $1 is not of the kind $2"
}
broken='monarch: build unknown\nmonarch: visible\nplayer 76561190000000001 [U:1:12345] some.one@example.org GLIBC_2.31 file@2.0\nmonarch: signal 11\n'
echo 201 > answer
printf "$broken" > data/next.txt
start game 'expect Send this log?' still 'press -1' 'expect with the developers'
arrived 1 crash
grep -q 'player <Steam ID> <Steam ID>\] <address> GLIBC_2.31 file@2.0' server/0-crash || { cat server/0-crash; fail 'the log says whose it is'; }
grep -q 'how the app ended: \[a crash\]' server/0-crash || fail 'the log does not have the words of Android'
[ "$(grep -c 'Send this log' data/log.txt)" = 1 ] || fail 'the player is asked twice'
start still; arrived 1 crash  # once is enough
well='monarch: build unknown\nmonarch: visible\n'
faulty="monarch: build unknown\nmonarch: visible\nmonarch: pipeline 1-2 draws nothing, the game goes on\n"
printf "$well" > data/next.txt; start still play still end still; arrived 1 crash
if grep -q 'had errors' data/log.txt; then fail 'errors of a game without any'; fi
# Games that go on in spite of errors.
printf "$faulty" > data/next.txt; start still play 'expect with the developers' end still; arrived 2 problem  # while it runs
printf "$faulty" > data/next.txt; start still play 'expect with the developers' end 'expect The game had errors' still; arrived 3 problem  # once for each run
printf "$faulty" > data/next.txt; start still play end 'expect with the developers'; arrived 4 problem  # too short for the watch
start log 'expect refuses some shaders'
mv data/send-logs said; printf "$faulty" > data/next.txt
start still play still still still; arrived 4 problem
if grep -q 'Send this log' data/log.txt; then fail 'a question in the middle of a game'; fi
start 'expect Send this log?' 'expect refuses some shaders' 'press -2' still; arrived 4 problem
[ -z "$(ls data/unsent)" ] || fail 'a log was left that the player does not want to send'
mv said data/send-logs; rm server/*-problem
printf "$broken" > data/next.txt; echo 503 > answer
start game 'expect will try again'
if grep -q "$(cat port)" data/log.txt; then fail 'the log has the address of the server'; fi
echo 201 > answer
start 'expect with the developers'; arrived 2 crash  # the next start sends what is left
[ -z "$(ls data/unsent)" ] || fail 'a log was left'
printf "$broken" > data/game/log.txt; start 'expect with the developers'; arrived 3 crash  # both ended at once
# Pushed away by the player, perhaps because the picture stood still.
closed='ApplicationExitInfo(user=0 process=org.example reason=5 (X) y)\nApplicationExitInfo(user=0 process=org.example:game reason=%s (X) y)\nApplicationExitInfo(user=0 process=org.example:game reason=%s (X) y)\n'
printf "$closed" 10 5 > ends; printf "$broken" > data/game/log.txt; start 'expect with the developers'; arrived 4 problem
grep -q '^monarch: closed by hand' server/3-problem || fail 'the log does not say that the player closed the game'
printf "$closed" 5 10 > ends; printf "$broken" > data/game/log.txt; start 'expect with the developers'; arrived 5 crash
rm ends
printf "$broken" > data/log.txt; echo 400 > answer
start 'expect does not take this log'; [ -z "$(ls data/unsent)" ] || fail 'a log was left that the server does not want'
echo 201 > answer
start log 'expect by itself' 'press -1' 'expect with the developers'; arrived 6 manual
start log 'expect Share as a file' 'press -3' 'expect starts an app' still; arrived 6 manual
start log 'press -2' still
printf "$broken" > data/next.txt
start game still; arrived 6 manual  # the player does not want it
start log 'expect does not send logs by itself' 'press -1' 'expect with the developers'; arrived 7 manual
rm data/assets/logs; printf "$broken" > data/log.txt
start share 'expect starts an app' still; arrived 7 manual
echo 'logs: they go to the server once the player agrees, also while a game goes on with errors, wait if it does not answer, and do not say whose they are'
