#!/bin/sh
# Build for the machine running the tests, or for the Linux release target
# with zig cc. No Node headers or libraries are needed.
set -eu
out=$1
src=$(dirname "$0")/npm-signal-group.c
if [ -n "${2:-}" ]; then
    # Compile against the target's POSIX headers, then leave libc symbols
    # for the running Node process (glibc or musl) to resolve.
    scratch=$(mktemp -d)
    object="$scratch/forwarder.o"
    trap 'rm -f "$object"; rmdir "$scratch"' 0
    python -m ziglang cc -target "$2" -Os -g0 -fPIC -c "$src" -o "$object"
    python -m ziglang ld.lld -shared "$object" -o "$out"
elif [ "$(uname -s)" = Darwin ]; then
    cc -bundle -undefined dynamic_lookup "$src" -o "$out"
else
    cc -nostdlib -shared -fPIC "$src" -o "$out"
fi
