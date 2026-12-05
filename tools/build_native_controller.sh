#!/bin/bash
set -euo pipefail

cd "$(dirname "$0")/.."
output="${1:-analysis/local/native-controller-v410}"
extra=(-I native)
if [[ -n "${2:-}" ]]; then
    extra+=(-DLEX480_PRECOMPILED_HOST "$2")
fi
if [[ -n "${3:-}" ]]; then
    extra+=(-DLEX480_PRECOMPILED_Z80 "$3")
fi
mkdir -p "$output"
temporary="$(mktemp -d "$output/.build.XXXXXX")"
trap 'rm -rf -- "$temporary"' EXIT

"${CXX:-clang++}" -std=c++20 -arch arm64 -O3 -flto=thin -Wall -Wextra -Werror -dynamiclib \
    native/hsp.cpp native/pcode_cpu.cpp native/live_controller.cpp "${extra[@]}" \
    -o "$temporary/liblex480_controller.dylib"
mv "$temporary/liblex480_controller.dylib" "$output/liblex480_controller.dylib"
file "$output/liblex480_controller.dylib"
