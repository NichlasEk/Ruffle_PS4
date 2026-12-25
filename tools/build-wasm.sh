#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WASM2C="${WASM2C:-/run/media/nichlas/Liteon500MB/FMan_PS4/third_party/wabt/build/wasm2c}"

if [[ ! -x "$WASM2C" ]]; then
    echo "ERROR: wasm2c not found at $WASM2C (set WASM2C=/path/to/wasm2c)" >&2
    exit 1
fi

echo "==> Building ruffle_ps4_core (wasm32-wasip1 release)..."
(cd "$ROOT/core_wasm" && cargo build --release --target wasm32-wasip1)

WASM="$ROOT/core_wasm/target/wasm32-wasip1/release/ruffle_ps4_core.wasm"
OUT_DIR="$ROOT/generated"
mkdir -p "$OUT_DIR"
rm -f "$OUT_DIR"/ruffle_core*.c "$OUT_DIR"/ruffle_core*.h

echo "==> Running wasm2c on $WASM..."
"$WASM2C" "$WASM" -o "$OUT_DIR/ruffle_core.c" -n ruffle_core --num-outputs=8

ls -lh "$OUT_DIR"/ruffle_core*
