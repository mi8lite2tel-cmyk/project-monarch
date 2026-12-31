#!/usr/bin/env python3
"""Lists and fetches the logs through Cloudflare's own API, for who can use the account of the server.

read.py list [<id>]   the logs, or only those after this one
read.py get <id>      one log as text
read.py delete <id>

The token comes from CLOUDFLARE_API_TOKEN, or from a proxy that adds it to the requests.
"""
import gzip, json, os, sys, urllib.parse, urllib.request

API = "https://api.cloudflare.com/client/v4/accounts"


def ask(path, method="GET"):
    request = urllib.request.Request(API + path, method=method, headers={"User-Agent": "monarch-logs"})
    if token := os.environ.get("CLOUDFLARE_API_TOKEN"):
        request.add_header("Authorization", "Bearer " + token)
    with urllib.request.urlopen(request, timeout=30) as answer:
        return answer.read()


def store():
    for account in json.loads(ask(""))["result"]:
        root = f"/{account['id']}/storage/kv/namespaces"
        for space in json.loads(ask(root + "?per_page=100"))["result"]:
            if space["title"].startswith("monarch-logs"):
                return f"{root}/{space['id']}"
    sys.exit("no store of the log server in this account")


def main():
    what, name = (sys.argv[1:] + ["", ""])[:2]
    if what not in ("list", "get", "delete") or (what != "list" and not name):
        sys.exit(__doc__)
    root = store()
    if what == "list":
        cursor = ""
        while True:
            page = json.loads(ask(f"{root}/keys?limit=1000&cursor={urllib.parse.quote(cursor)}"))
            for key in page["result"]:
                if key["name"] > name:
                    m = key.get("metadata") or {}
                    print(key["name"], m.get("kind"), "build", m.get("build"), m.get("size"), "bytes")
            cursor = page["result_info"].get("cursor")
            if not cursor:
                return
    value = ask(f"{root}/values/{urllib.parse.quote(name, safe='')}", "GET" if what == "get" else "DELETE")
    if what == "get":
        sys.stdout.buffer.write(gzip.decompress(value) if value[:2] == b"\x1f\x8b" else value)


main()
