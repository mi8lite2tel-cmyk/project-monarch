#!/bin/sh
# Usage: JAVA_HOME=<folder of a JDK> web.sh <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1"; cd "$1"
"${CXX:-clang++-20}" -std=c++20 -O1 -Wall -Wextra -Werror -I"${JAVA_HOME:?}/include" -I"$JAVA_HOME/include/linux" "$here/web.cpp" "$here/../../android/web.cpp" \
  -L"$JAVA_HOME/lib/server" -Wl,-rpath,"$JAVA_HOME/lib/server" -ljvm -o web
head -c 3000000 /dev/urandom > file
cat > server.py <<'END'
import http.server, re
content = open('file', 'rb').read()
class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/none': return self.send_error(404)
        assert self.headers['User-Agent'] == 'Monarch'
        part = re.fullmatch(r'bytes=(\d+)-', self.headers.get('Range', ''))
        start = int(part[1]) if part and self.path == '/file' else 0
        self.send_response(206 if start else 200)
        self.send_header('Content-Length', str(len(content) - start))
        self.end_headers()
        self.wfile.write(content[start:start + 1000] if self.path == '/broken' else content[start:])
    def log_message(self, *a): pass
server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
open('port', 'w').write(str(server.server_port) + '\n')
server.serve_forever()
END
rm -f port; python3 server.py & server=$!
trap 'kill $server' EXIT
for try in $(seq 50); do [ -s port ] && break; sleep 0.1; done
./web "http://127.0.0.1:$(cat port)" file 2> errors.txt || { cat errors.txt; exit 1; }
