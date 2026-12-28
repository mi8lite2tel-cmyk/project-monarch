#!/usr/bin/env python3
"""Recompiles an x86-64 Linux program with every library it needs.

Usage: recompile.py <monarchc> <output dir> <program> [more libraries...] [-- monarchc options]
       recompile.py --learn <output dir> <profile>

The result is one ARM64 library per x86 file, named after the content of that
file, so a file that did not change is not built again until monarchc changes.
Libraries that a program opens later by name have to be listed by hand.

--learn makes the next build faster where the program used misaligned addresses
(docs/architecture.md 6.4): build with MONARCH_KEEP_DEBUG=1, run the program with
MONARCH_PROFILE=<profile>, learn, then build again. What was learned stays in
<output dir>/<hash>.misaligned.
"""
import functools
import os
import re
import subprocess
import sys

import misaligned_profile

CXX = os.environ.get("MONARCH_LINKER", "aarch64-linux-gnu-g++")


def answer(*options):
    """What the linker's compiler says about itself."""
    return subprocess.run([CXX, *options], capture_output=True, text=True, check=True).stdout.strip()


def foreign_symbols(library):
    """Names that neither this library nor the runtime has. Linux may find them in a library
    of the system by luck, Android's loader refuses to open such a file."""
    p = subprocess.run([answer("-print-prog-name=nm"), "-D", "-u", library], capture_output=True, text=True, check=True)
    return [n for line in p.stdout.splitlines() if not (n := line.split()[-1]).startswith("monarch_")]


@functools.cache
def libraries(path):
    """The files the system loader would map for this one, including itself."""
    p = subprocess.run(["ldd", path], capture_output=True, text=True)
    if missing := re.findall(r"^\s*(\S+) => not found", p.stdout, re.M):
        sys.exit(f"{path} needs libraries that are not installed: {', '.join(missing)}")
    return [os.path.realpath(f) for f in re.findall(r"(\S*/\S+) \(0x", p.stdout)]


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
    names = {}
    # Libraries before the files that call them: those need a real subset of the same files.
    for f in sorted(dict.fromkeys(f for r in roots for f in [r, *libraries(r)]), key=lambda f: len(libraries(f))):
        name = names[f] = subprocess.run([monarchc, f, "--print-hash"], capture_output=True, text=True, check=True).stdout.strip()
        target = os.path.join(out, name + ".so")
        if os.path.exists(target) and os.path.getmtime(target) >= os.path.getmtime(monarchc):
            continue
        parts = target + ".parts"
        known = os.path.join(out, name + ".misaligned")
        learned = ["--misaligned", known] if os.path.exists(known) else []
        # A library in a cycle may still be missing here. Calls to it just stay slower.
        contracts = [os.path.join(out, names[n] + ".contracts") for n in libraries(f) if n in names and n != f]
        needs = [x for c in contracts if os.path.exists(c) for x in ("--needs", c)]
        with open(os.path.join(out, name + ".log"), "w") as log:
            log.write(f + "\n")
            log.flush()
            subprocess.run([monarchc, f, "-o", parts, "--program", *learned, *needs, *options], stdout=log, check=True)
        objects = os.path.join(parts, "objects.txt")
        with open(objects, "w") as f_objects:
            f_objects.writelines(os.path.join(parts, o) + "\n" for o in sorted(os.listdir(parts)) if o.endswith(".o"))
        subprocess.run([CXX, "-shared", "-nostdlib", "-Wl,-z,max-page-size=16384", *([] if os.environ.get("MONARCH_KEEP_DEBUG") else ["-Wl,--strip-debug"]), f"@{objects}", answer("-print-libgcc-file-name"), "-o", target + ".new"], check=True)
        if foreign := foreign_symbols(target + ".new"):
            sys.exit(f"{f}: the runtime does not have {', '.join(foreign)}")
        os.rename(os.path.join(parts, "contracts.txt"), os.path.join(out, name + ".contracts"))
        os.rename(target + ".new", target)
        subprocess.run(["rm", "-r", parts], check=True)
        print(f"{os.path.basename(f)}: {os.path.getsize(target) / 1e6:.1f} MB", flush=True)


if __name__ == "__main__":
    main()
