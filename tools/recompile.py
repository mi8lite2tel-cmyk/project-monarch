#!/usr/bin/env python3
"""Recompiles an x86-64 Linux program with every library it needs.

Usage: recompile.py <monarchc> <output dir> <program> [more libraries...] [-- monarchc options]

The result is one ARM64 library per x86 file, named after the content of that
file, so a file that did not change is not built again. Libraries that a program
opens later by name have to be listed by hand.
"""
import os
import re
import subprocess
import sys

CXX = os.environ.get("MONARCH_LINKER", "aarch64-linux-gnu-g++")


def libraries(path):
    """The files the system loader would map, including itself."""
    p = subprocess.run(["ldd", path], capture_output=True, text=True)
    if missing := re.findall(r"^\s*(\S+) => not found", p.stdout, re.M):
        sys.exit(f"{path} needs libraries that are not installed: {', '.join(missing)}")
    return [os.path.realpath(f) for f in re.findall(r"(/\S+) \(0x", p.stdout)]


def main():
    args, options = sys.argv[1:], ["--target", "aarch64-linux-gnu"]
    if "--" in args:
        i = args.index("--")
        args, options = args[:i], options + args[i + 1 :]
    if len(args) < 3:
        sys.exit(__doc__)
    monarchc, out, roots = os.path.abspath(args[0]), os.path.abspath(args[1]), [os.path.realpath(p) for p in args[2:]]
    os.makedirs(out, exist_ok=True)
    files = list(dict.fromkeys(f for r in roots for f in [r, *libraries(r)]))
    for f in files:
        name = subprocess.run([monarchc, f, "--print-hash"], capture_output=True, text=True, check=True).stdout.strip()
        target = os.path.join(out, name + ".so")
        if os.path.exists(target):
            continue
        parts = target + ".parts"
        with open(os.path.join(out, name + ".log"), "w") as log:
            log.write(f + "\n")
            log.flush()
            subprocess.run([monarchc, f, "-o", parts, "--program", *options], stdout=log, check=True)
        objects = os.path.join(parts, "objects.txt")
        with open(objects, "w") as f_objects:
            f_objects.writelines(os.path.join(parts, o) + "\n" for o in sorted(os.listdir(parts)) if o.endswith(".o"))
        subprocess.run([CXX, "-shared", "-nostdlib", "-Wl,-z,max-page-size=16384", *([] if os.environ.get("MONARCH_KEEP_DEBUG") else ["-Wl,--strip-debug"]), f"@{objects}", "-o", target + ".new"], check=True)
        os.rename(target + ".new", target)
        subprocess.run(["rm", "-r", parts], check=True)
        print(f"{os.path.basename(f)}: {os.path.getsize(target) / 1e6:.1f} MB", flush=True)


if __name__ == "__main__":
    main()
