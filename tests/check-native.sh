#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build
flags=(-std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -ffp-contract=off -Iruntime)
"${CC:-clang}" "${flags[@]}" -Ihal tests/scanout.c -o build/test-scanout
"${CC:-clang}" "${flags[@]}" -Iruntime/wasm_rt -Igenerated tests/raster.c runtime/raster.c -lm -o build/test-raster
"${CC:-clang}" "${flags[@]}" -Ihal tests/media.c hal/media.c -o build/test-media
build/test-scanout
build/test-raster
build/test-media
