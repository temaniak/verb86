#!/bin/bash
set -euo pipefail

cd "$(dirname "$0")/.."
output="analysis/local/native-v410"
mkdir -p "$output"
temporary="$(mktemp -d "$output/.build.XXXXXX")"
trap 'rm -rf -- "$temporary"' EXIT

"${CXX:-clang++}" -std=c++20 -arch arm64 -O3 -Wall -Wextra -Werror -dynamiclib \
    native/hsp.cpp -o "$temporary/liblex480_hsp.dylib"
mv "$temporary/liblex480_hsp.dylib" "$output/liblex480_hsp.dylib"
file "$output/liblex480_hsp.dylib"
