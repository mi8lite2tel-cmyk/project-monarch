#!/bin/sh
# Turns the addresses written by monarch_write_misaligned() into the profile that
# `monarchc --misaligned` reads: image offsets of the x86 instructions.
# Usage: misaligned-profile.sh <recompiled program> <addresses> > profile
set -eu
"${ADDR2LINE:-aarch64-linux-gnu-addr2line}" -e "$1" < "$2" | sed -n 's/.*:\([1-9][0-9]*\).*/\1/p' | sort -nu | xargs -r printf '%x\n'
