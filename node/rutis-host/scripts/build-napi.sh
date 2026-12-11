#!/bin/sh
# Compile the zero-dependency Node-API shim (native/rutis_napi.c) directly
# against crates/rutis-ffi/include/rutis_ffi.h and librutis_ffi.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pkg_dir=$(dirname -- "$script_dir")
repo_root=$(dirname -- "$(dirname -- "$pkg_dir")")

src_core="$pkg_dir/native/rutis_napi.c"
src_fast="$pkg_dir/native/rutis_napi_fast.c"
out="${1:-$pkg_dir/native/rutis_napi.node}"
ffi_include="${RUTIS_FFI_INCLUDE:-$repo_root/crates/rutis-ffi/include}"

if [ -n "${RUTIS_FFI_LIB_DIR:-}" ]; then
    ffi_lib_dir="$RUTIS_FFI_LIB_DIR"
elif [ -n "${CARGO_TARGET_DIR:-}" ] && [ -d "$CARGO_TARGET_DIR/release" ] && ls "$CARGO_TARGET_DIR/release"/librutis_ffi.* >/dev/null 2>&1; then
    ffi_lib_dir="$CARGO_TARGET_DIR/release"
elif [ -n "${CARGO_TARGET_DIR:-}" ] && [ -d "$CARGO_TARGET_DIR/debug" ] && ls "$CARGO_TARGET_DIR/debug"/librutis_ffi.* >/dev/null 2>&1; then
    ffi_lib_dir="$CARGO_TARGET_DIR/debug"
elif [ -d "$repo_root/target/release" ] && ls "$repo_root/target/release"/librutis_ffi.* >/dev/null 2>&1; then
    ffi_lib_dir="$repo_root/target/release"
else
    ffi_lib_dir="$repo_root/target/debug"
fi

node_bin=$(node -p 'process.execPath')
node_include="${NODE_INCLUDE_DIR:-$(dirname -- "$(dirname -- "$node_bin")")/include/node}"

if [ ! -f "$node_include/node_api.h" ]; then
    echo "build-napi.sh: node_api.h not found at $node_include" >&2
    exit 1
fi

if [ "$(uname -s)" = Darwin ]; then
    cc -std=c11 -O2 -Wall -Wextra -Werror -bundle -undefined dynamic_lookup \
        -I"$node_include" -I"$ffi_include" \
        "$src_core" "$src_fast" -L"$ffi_lib_dir" -lrutis_ffi -Wl,-rpath,"$ffi_lib_dir" \
        -o "$out"
else
    cc -std=c11 -O2 -Wall -Wextra -Werror -shared -fPIC \
        -I"$node_include" -I"$ffi_include" \
        "$src_core" "$src_fast" -L"$ffi_lib_dir" -lrutis_ffi -Wl,-rpath,"$ffi_lib_dir" \
        -o "$out"
fi
