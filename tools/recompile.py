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

With MONARCH_CACHE=<dir> finished libraries are also kept there and shared between
output directories. Two builds that need the same library at once build it once.

MONARCH_OPTIONS holds more options for monarchc, for example --draft.
"""
import fcntl
import functools
import hashlib
import os
import re
import shutil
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


def recompile(monarchc, source, target, options):
    """Builds <target>.so and <target>.contracts."""
    library, parts = target + ".so", target + ".so.parts"
    shutil.rmtree(parts, ignore_errors=True)
    with open(target + ".log", "w") as log:
        log.write(source + "\n")
        log.flush()
        subprocess.run([monarchc, source, "-o", parts, "--program", *options], stdout=log, check=True)
    objects = os.path.join(parts, "objects.txt")
    with open(objects, "w") as f:
        f.writelines(os.path.join(parts, o) + "\n" for o in sorted(os.listdir(parts)) if o.endswith(".o"))
    subprocess.run([CXX, "-shared", "-nostdlib", "-Wl,-z,max-page-size=16384", *([] if os.environ.get("MONARCH_KEEP_DEBUG") else ["-Wl,--strip-debug"]), f"@{objects}", answer("-print-libgcc-file-name"), "-o", library + ".new"], check=True)
    if foreign := foreign_symbols(library + ".new"):
        sys.exit(f"{source}: the runtime does not have {', '.join(foreign)}")
    os.rename(os.path.join(parts, "contracts.txt"), target + ".contracts")
    os.rename(library + ".new", library)
    shutil.rmtree(parts)


@functools.cache
def content(path):
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def recompile_once(cache, monarchc, source, target, options):
    """The same through the cache. The key is everything the result depends on."""
    key = [content(monarchc), content(source), CXX, answer("--version"), os.environ.get("MONARCH_KEEP_DEBUG", "")]
    key += [os.path.basename(o) + content(o) if os.path.exists(o) else o for o in options]
    kept = os.path.join(cache, hashlib.sha256("\n".join(key).encode()).hexdigest())
    os.makedirs(cache, exist_ok=True)
    with open(kept + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not os.path.exists(kept + ".so"):  # the last file that a build makes
            recompile(monarchc, source, kept, options)
    for kind in (".log", ".contracts", ".so"):
        shutil.copyfile(kept + kind, target + kind + ".new")
        os.rename(target + kind + ".new", target + kind)


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--learn":
        return learn(*sys.argv[2:])
    args, options = sys.argv[1:], ["--target", "aarch64-linux-gnu"]
    if "--" in args:
        i = args.index("--")
        args, options = args[:i], options + args[i + 1 :]
    options += os.environ.get("MONARCH_OPTIONS", "").split()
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
        known = os.path.join(out, name + ".misaligned")
        learned = ["--misaligned", known] if os.path.exists(known) else []
        # A library in a cycle may still be missing here. Calls to it just stay slower.
        contracts = [os.path.join(out, names[n] + ".contracts") for n in libraries(f) if n in names and n != f]
        needs = [x for c in contracts if os.path.exists(c) for x in ("--needs", c)]
        build = functools.partial(recompile_once, cache) if (cache := os.environ.get("MONARCH_CACHE")) else recompile
        build(monarchc, f, os.path.join(out, name), [*learned, *needs, *options])
        print(f"{os.path.basename(f)}: {os.path.getsize(target) / 1e6:.1f} MB", flush=True)


if __name__ == "__main__":
    main()
