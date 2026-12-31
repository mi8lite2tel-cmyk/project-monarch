#!/usr/bin/env python3
"""What Android's loader would refuse in the app, by the rules in bionic's linker_phdr.cpp and
linker.cpp. The stand-in for the phone uses the loader of Linux, which forgives more.

Usage: loader.py <unpacked APK>
"""
import glob
import re
import subprocess
import sys

app = sys.argv[1]
core = app + "/lib/arm64-v8a/libmonarch.so"
start = app + "/lib/arm64-v8a/libmonarch-start.so"
translator = glob.glob(app + "/lib/arm64-v8a/libmonarchc.so")  # makes the modules on the phone
modules = sorted(glob.glob(app + "/assets/game/modules/*.so"))


def run(*command):
    return subprocess.run(command, capture_output=True, text=True, check=True).stdout


def names(*options):
    return {line.split()[-1].split("@")[0] for line in run("nm", "-D", *options).splitlines()}


def problems(library):
    text = run("readelf", "-hlSdW", library)
    if re.search(r"TEXTREL", text):
        yield "changes its code while it is loaded"
    if re.search(r"^\s*LOAD .* RWE ", text, re.M):
        yield "has memory that is writable and executable"
    if not re.search(r"\((GNU_)?HASH\)", text):
        yield "has no table of names"
    # 16 KB is the page size of the newest phones.
    for start, place in re.findall(r"^\s*LOAD\s+(0x\w+)\s+(0x\w+)", text, re.M):
        if (int(start, 16) - int(place, 16)) % 16384:
            yield "does not fit pages of 16 KB"
    segment = re.search(r"^\s*DYNAMIC\s+(0x\w+)\s+(0x\w+)", text, re.M)
    section = re.search(r"\.dynamic\s+DYNAMIC\s+(\w+)\s+(\w+)", text)
    if not segment or not section or [int(x, 16) for x in segment.groups()] != [int(x, 16) for x in section.groups()[::-1]]:
        yield "has no section header for its dynamic section"


bad = {f: list(problems(f)) for f in [core, start, *translator, *modules]}
runtime = names("--defined-only", core)
for f in modules:
    if missing := sorted(names("-u", f) - runtime):
        bad[f].append("needs " + ", ".join(missing))
    if "(NEEDED)" in run("readelf", "-dW", f):
        bad[f].append("asks for another library")
allowed = {"libandroid.so", "libc.so", "libdl.so", "liblog.so", "libm.so", "libz.so"}
for f in [core, start, *translator]:
    if others := set(re.findall(r"\(NEEDED\).*\[(.*)\]", run("readelf", "-dW", f))) - allowed:
        bad[f].append("asks for " + ", ".join(sorted(others)))
if translator and names("--defined-only", translator[0]) != {"monarch_translate", "monarch_translate_piece"}:
    bad[translator[0]].append("shows more or less than its two functions")
if names("--defined-only", start) != {"ANativeActivity_onCreate"}:
    bad[start].append("shows more or less than its one function")
for f, why in bad.items():
    if why:
        print(f"{f[len(app) + 1:]} {'; '.join(why)}")
if any(bad.values()):
    sys.exit("Android's loader would refuse the app")
print(f"{len(bad)} libraries fit Android's loader")
