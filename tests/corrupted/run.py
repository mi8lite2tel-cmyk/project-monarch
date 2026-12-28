#!/usr/bin/env python3
"""Feeds damaged x86-64 programs to monarchc: it may refuse them, but not crash.

Usage: run.py <monarchc> <work dir> [count]
Best used with a build configured with -DMONARCH_SANITIZE=ON, where every read
outside a buffer, undefined operation or memory leak also counts as a crash.
"""
import os
import random
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

SOURCE = """
int add(int a, int b) { return a + b; }
int choose(int x) {
  switch (x) { case 0: return 5; case 1: return add(x, 2); case 2: return 9; case 3: return 77; case 4: return add(1, x); case 5: return 3; }
  return 0;
}
int (*pointer)(int) = choose;
// Data between functions can look like this: a jump into another segment.
__asm__(".globl far; .type far, @function; far: ljmp *(%rdi); .size far, .-far");
__asm__(".globl far_call; .type far_call, @function; far_call: lcall *(%rdi); lretq; .size far_call, .-far_call");
"""
NUMBERS = [b"\xff" * 8, b"\0" * 8, (1 << 63).to_bytes(8, "little")]


def damage(data, seed, code):
    r = random.Random(seed)
    d = bytearray(data)
    where = seed % 5
    if where == 0:
        d = d[: r.randrange(1, len(d))]
    # Headers, the section table at the end, the code, or anywhere.
    lo, hi = {1: (0, min(1024, len(d))), 2: (max(0, len(d) - 2000), len(d)), 3: code}.get(where, (0, len(d)))
    for _ in range(r.choice([1, 4, 32])):
        p = r.randrange(lo, hi)
        d[p] = r.choice([0, 127, 128, 255, r.randrange(256)])
        if r.random() < 0.3 and p + 8 < len(d):
            d[p : p + 8] = r.choice(NUMBERS + [r.randbytes(8)])
    return d


def main():
    monarchc, work, count = os.path.abspath(sys.argv[1]), sys.argv[2], int(sys.argv[3]) if len(sys.argv) > 3 else 400
    os.makedirs(work, exist_ok=True)
    source, program = os.path.join(work, "sample.c"), os.path.join(work, "sample.so")
    with open(source, "w") as f:
        f.write(SOURCE)
    subprocess.run(["gcc", "-O2", "-fno-tree-switch-conversion", "-shared", "-fPIC", "-nostdlib", source, "-o", program], check=True)
    with open(program, "rb") as f:
        data = f.read()
    sections = subprocess.run(["readelf", "-SW", program], capture_output=True, text=True, check=True).stdout
    at, size = (int(x, 16) for x in re.search(r" \.text\s+PROGBITS\s+\w+ (\w+) (\w+)", sections).groups())
    code = (at, at + size)

    def attempt(seed):
        path = os.path.join(work, f"damaged-{seed}")
        with open(path, "wb") as f:
            f.write(damage(data, seed, code))
        try:
            p = subprocess.run([monarchc, path, "-o", path + ".parts", "--program", "--jobs", "1"], capture_output=True, text=True, errors="replace", timeout=60)
            bad = p.returncode not in (0, 1) or "runtime error" in p.stderr or "Sanitizer" in p.stderr or "internal error" in p.stderr
            what = f"exit code {p.returncode}"
        except subprocess.TimeoutExpired:
            bad, what = True, "no answer in 60 seconds"
        if bad:
            return f"{path}: {what}"
        os.unlink(path)
        shutil.rmtree(path + ".parts", ignore_errors=True)

    subprocess.run([monarchc, program, "-o", os.path.join(work, "whole"), "--program"], check=True, stdout=subprocess.DEVNULL)
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        failures = [f for f in pool.map(attempt, range(count)) if f]
    print(f"{count} damaged programs, {len(failures)} crashes", *failures[:20], sep="\n")
    return bool(failures)


if __name__ == "__main__":
    sys.exit(main())
