#!/usr/bin/env python3
"""Makes steam/libraries.txt: where the libraries of Ubuntu 20.04 for x86-64 can be loaded from.

A game may need a library that neither it nor the app brings. The app looks for its name in this
list, loads the package from Ubuntu and checks it with the SHA-256 from here (steam/libraries.cpp).
The list is made from the release itself, whose packages Ubuntu never removes or changes, and
whose signature is checked here. Libraries that the app has to provide itself are left out.

Usage: libraries.py <work dir> <libraries.txt>      needs gpgv and ubuntu-keyring
"""
import gzip, hashlib, os, re, subprocess, sys, urllib.request

BASE = "https://archive.ubuntu.com/ubuntu/"
KEYS = "/usr/share/keyrings/ubuntu-archive-keyring.gpg"
# The C library and its parts, the graphics driver, sound and devices: these are Monarch's own or
# bound to the version of the C library that comes with the app.
OWN = re.compile(r"lib(c|m|dl|rt|pthread|util|resolv|nsl|crypt|anl|BrokenLocale|thread_db|SegFault|memusage|pcprofile|mvec|nss_\w+|gcc_s|stdc\+\+|vulkan|asound|udev|"
                 r"GL|GLX|EGL|OpenGL|GLdispatch|GLESv1_CM|GLESv2|GLX_\w+|EGL_\w+|gbm|drm\w*|glapi|vdpau\w*|va|va-\w+)(-[\d.]+)?\.so")

work, out = sys.argv[1:]
os.makedirs(work, exist_ok=True)

def get(path, sha256=None):
    name = os.path.join(work, path.replace("/", "_"))
    if not os.path.exists(name):
        urllib.request.urlretrieve(BASE + path, name + ".part")
        os.rename(name + ".part", name)
    data = open(name, "rb").read()
    if sha256 and hashlib.sha256(data).hexdigest() != sha256: sys.exit(path + " is damaged")
    return data

signed = os.path.join(work, "Release")
get("dists/focal/InRelease")
subprocess.run(["gpgv", "--quiet", "--keyring", KEYS, "--output", signed, os.path.join(work, "dists_focal_InRelease")], check=True)
sums = dict((m[2], m[1]) for m in re.finditer(r"^ ([0-9a-f]{64}) +\d+ (\S+)$", open(signed).read(), re.M))

packages = {}  # name -> url, size, sha256
for part in ("main", "universe"):
    path = part + "/binary-amd64/Packages.gz"
    for entry in gzip.decompress(get("dists/focal/" + path, sums[path])).decode().split("\n\n"):
        f = dict(line.split(": ", 1) for line in entry.split("\n") if ": " in line and line[0] != " ")
        if f: packages[f["Package"]] = (f["Filename"].removeprefix("pool/"), f["Size"], f["SHA256"])

libraries = {}
contents = "Contents-amd64.gz"
for line in gzip.decompress(get("dists/focal/" + contents, sums.get(contents))).decode(errors="replace").split("\n"):
    m = re.match(r"(?:usr/)?lib/x86_64-linux-gnu/(lib[^/\s]+\.so(?:\.\w+){1,2})\s+(\S+)$", line)
    if not m or OWN.match(m[1]): continue
    # Several packages may have the file. The one that is named after the library is the usual one.
    names = sorted((p.split("/")[-1] for p in m[2].split(",")), key=lambda p: (bool(re.search(r"dbg|dev|udeb|cross|-(gnutls|nss|mt|cuda|debug)", p)), len(p), p))
    names = [n for n in names if n in packages]
    if names: libraries[m[1]] = names[0]

# "libssl.so.1.1" is a name that programs ask for, "libpng16.so.16.37" is only the file behind one.
libraries = {n: p for n, p in libraries.items() if n.rsplit(".", 1)[0] not in libraries}

used = sorted(set(libraries.values()))
number = {p: i for i, p in enumerate(used)}
with open(out, "w") as f:
    f.write("# Made by steam/libraries.py from Ubuntu 20.04: packages (place, size, SHA-256), then libraries with the number of their package\n")
    for p in used: f.write(" ".join(packages[p]) + "\n")
    f.write("\n")
    for name in sorted(libraries): f.write(f"{name} {number[libraries[name]]}\n")
print(len(libraries), "libraries in", len(used), "packages")
