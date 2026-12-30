#!/bin/sh
# Android changes how many processors an app may use while it translates. The files must stay the
# same: here all but one processor go away after the first library.
# Usage: run.sh <monarchc> <work dir>
set -eu
monarchc=$(realpath "$1"); mkdir -p "$2"; cd "$2"; rm -rf all one
library=/lib/x86_64-linux-gnu/libstdc++.so.6
"$monarchc" --install all --draft --target aarch64-linux-gnu "$library" > all.txt 2>&1
"$monarchc" --install one --draft --target aarch64-linux-gnu "$library" > one.txt 2>&1 &
while kill -0 $! 2> /dev/null && ! ls one/*.so > /dev/null 2>&1; do sleep 0.02; done
taskset -p -c 0 $! > /dev/null
wait $! || { tail -n 3 one.txt; echo "threads: the translation broke off"; exit 1; }
for f in all/*.so all/*.contracts; do cmp "$f" "one/$(basename "$f")"; done
echo "threads: the same $(ls one/*.so | wc -l) files when processors go away"
