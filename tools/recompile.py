#!/usr/bin/env python3
"""Recompiles an x86-64 Linux program with every library it needs.

Usage: recompile.py <monarchc> <output dir> <program> [more libraries...] [-- monarchc options]
       recompile.py --learn <output dir> <profile>

The result is one ARM64 library per x86 file, named after the content of that
file, so a file that did not change is not built again. Libraries that a program
opens later by name have to be listed by hand.

--learn makes the next build faster where the program used misaligned addresses
(docs/architecture.md 6.4): build with MONARCH_KEEP_DEBUG=1, run the program with
MONARCH_PROFILE=<profile>, learn, then build again. What was learned stays in
<output dir>/<hash>.misaligned.
"""
import os
import re
import subprocess
import sys

import misaligned_profile

CXX = os.environ.get("MONARCH_LINKER", "aarch64-linux-gnu-g++")


def libraries(path):
    """The files the system loader would map, including itself."""
    p = subprocess.run(["ldd", path], capture_output=True, text=True)
    if missing := re.findall(r"^\s*(\S+) => not found", p.stdout, re.M):
        sys.exit(f"{path} needs libraries that are not installed: {', '.join(missing)}")
    return [os.path.realpath(f) for f in re.findall(r"(/\S+) \(0x", p.stdout)]


def learn(out, profile):
    """Adds what a run found to <hash>.misaligned and drops those libraries, so that they are built again."""
    for path, sites in sorted(misaligned_profile.read(profile).items()):
        name = os.path.basename(path)
        target = os.path.join(out, name)
        if not os.path.exists(target):
            print(f"{name}: not there any more, so its part of the profile cannot be used")
            continue
        found = misaligned_profile.convert(target, sites)
        if not found:
            print(f"{name}: nothing learned, was it built with MONARCH_KEEP_DEBUG=1?")
            continue
        known = os.path.splitext(target)[0] + ".misaligned"
        if os.path.exists(known):
            with open(known) as f:
                found |= set(f.read().splitlines())
        with open(known, "w") as f:
            f.writelines(line + "\n" for line in sorted(found))
        os.remove(target)
        print(f"{name}: {len(found)} places")


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--learn":
        return learn(*sys.argv[2:])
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
        known = os.path.join(out, name + ".misaligned")
        learned = ["--misaligned", known] if os.path.exists(known) else []
        with open(os.path.join(out, name + ".log"), "w") as log:
            log.write(f + "\n")
            log.flush()
            subprocess.run([monarchc, f, "-o", parts, "--program", *learned, *options], stdout=log, check=True)
        objects = os.path.join(parts, "objects.txt")
        with open(objects, "w") as f_objects:
            f_objects.writelines(os.path.join(parts, o) + "\n" for o in sorted(os.listdir(parts)) if o.endswith(".o"))
        subprocess.run([CXX, "-shared", "-nostdlib", "-Wl,-z,max-page-size=16384", *([] if os.environ.get("MONARCH_KEEP_DEBUG") else ["-Wl,--strip-debug"]), f"@{objects}", "-o", target + ".new"], check=True)
        os.rename(target + ".new", target)
        subprocess.run(["rm", "-r", parts], check=True)
        print(f"{os.path.basename(f)}: {os.path.getsize(target) / 1e6:.1f} MB", flush=True)


if __name__ == "__main__":
    main()
