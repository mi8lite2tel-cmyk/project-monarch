#!/usr/bin/env python3
"""The notices of the files named on standard input, as far as they are in the source folder, each once.

Usage: licenses.py <source folder> <folder that the names are relative to>
"""
import os
import re
import sys

source = os.path.realpath(sys.argv[1])
notices = {}
for name in sys.stdin.read().splitlines():
    path = os.path.realpath(os.path.join(sys.argv[2], name))
    if not path.startswith(source + "/") or not os.path.isfile(path):
        continue
    with open(path, encoding="utf-8", errors="replace") as f:
        start = f.read(20000)
    found = re.findall(r"/\*.*?\*/|(?:^//.*\n)+", start, re.S | re.M)
    notice = "\n".join(c for c in found if re.search(r"copyright|spdx|permission is hereby|public domain", c, re.I))
    if notice:
        lines = [re.sub(r"^\s*(/\*+|\*/|\*|//)?\s?|\s*\*/$", "", line).rstrip() for line in notice.splitlines()]
        notices.setdefault("\n".join(lines).strip(), []).append(os.path.relpath(path, source))
print("The video driver in this app is Turnip, a part of Mesa (https://mesa3d.org). Notices of its source files:")
for notice, files in sorted(notices.items(), key=lambda n: -len(n[1])):
    print("\n" + "-" * 72 + "\n" + ", ".join(sorted(files)) + "\n\n" + notice)
with open(source + "/licenses/MIT", encoding="utf-8") as f:
    print("\n" + "-" * 72 + "\nSPDX-License-Identifier: MIT means\n\n" + f.read().split("License-Text:")[1].strip())
