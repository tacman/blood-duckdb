#!/bin/sh
# Build and run the plain-C shim test against the system libduckdb.
set -eu
here=$(cd "$(dirname "$0")/../.." && pwd)
out=${TMPDIR:-/tmp}/bdk-shim-test
libdir=${DUCKDB_LIB_DIR:-/opt/homebrew/lib}
cc -std=c11 -Wall -Wextra -O1 -I"$here/vendor/include" "$here/shim/duckdb_shim.c" "$here/shim/test/shim_test.c" \
    -L"$libdir" -Wl,-rpath,"$libdir" -lduckdb -o "$out"
dir=$(mktemp -d "${TMPDIR:-/tmp}/bdk-shim.XXXXXX")
BDK_TEST_DIR=$dir "$out"
rm -rf "$dir"
