#!/usr/bin/env python3
"""Turns what monarch_write_misaligned() wrote into the profile for `monarchc --misaligned`.

Usage: misaligned_profile.py <recompiled program> <written file> > profile

The program needs its debug lines: they lead from an ARM instruction to the x86
one. LLVM drops the line when it merges two instructions. Then the profile names
the function and the kind of access, and monarchc treats all of them alike.
"""
import os
import re
import subprocess
import sys

ADDR2LINE = os.environ.get("ADDR2LINE", "aarch64-linux-gnu-addr2line")


def read(path):
    """The written file as {program: [(address, kind of access), ...]}."""
    sites = {}
    with open(path) as f:
        for line in f:
            address, kind, _, program = line.rstrip("\n").split(" ", 3)
            sites.setdefault(program, []).append((address, kind))
    return sites


def convert(program, sites):
    """The profile lines for the sites of one program."""
    asked = "".join(address + "\n" for address, _ in sites)
    lines = subprocess.run([ADDR2LINE, "-f", "-e", program], input=asked, capture_output=True, text=True, check=True).stdout.splitlines()
    found = set()
    for (_, kind), name, place in zip(sites, lines[::2], lines[1::2]):
        line = re.search(r":(\d+)", place)
        function = re.fullmatch(r"monarch_(?:fn|body)_([0-9a-f]+)", name)
        if line and int(line[1]):
            found.add(f"{int(line[1]):x}")
        elif function:
            found.add(f"{function[1]} {kind}")
    return found


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    for line in sorted(set().union(*(convert(sys.argv[1], sites) for sites in read(sys.argv[2]).values()))):
        print(line)
