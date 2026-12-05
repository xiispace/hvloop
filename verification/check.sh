#!/usr/bin/env bash
# Run from the repository root after building the extension.
set -euo pipefail

scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
cc -Isrc/hvloop -Ivendor/libhv/event -Ivendor/libhv/base -Ivendor/libhv/include/hv \
    verification/sockaddr.c -o "$scratch/sockaddr"
"$scratch/sockaddr"

z3 verification/event_loop.smt2 > "$scratch/results"
printf 'unsat\nunsat\n' | diff -u - "$scratch/results"
