#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_dir="$(cd -- "$script_dir/.." && pwd)"

export OO_PS4_TOOLCHAIN="${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}"
fself_tool="${CREATE_FSELF:-$OO_PS4_TOOLCHAIN/bin/linux/create-fself}"

cmake -S "$repo_dir" -B "$repo_dir/build-ps4" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$repo_dir/cmake/openorbis.cmake"

cmake --build "$repo_dir/build-ps4" -j"$(nproc)"

mkdir -p "$repo_dir/build-ps4/runtime"
cp "$repo_dir/build-ps4/ruffle_ps4.elf" "$repo_dir/build-ps4/ruffle_ps4.stripped.elf"
llvm-strip --strip-debug "$repo_dir/build-ps4/ruffle_ps4.stripped.elf" || true

"$fself_tool" \
    -in="$repo_dir/build-ps4/ruffle_ps4.stripped.elf" \
    -out="$repo_dir/build-ps4/runtime/ruffle_ps4.oelf" \
    --eboot "$repo_dir/build-ps4/runtime/eboot.bin" \
    --paid 0x3800000000000011

echo "=== Ruffle PS4 eboot.bin Build Complete ==="
ls -lh "$repo_dir/build-ps4/runtime/eboot.bin"
sha256sum "$repo_dir/build-ps4/runtime/eboot.bin"
