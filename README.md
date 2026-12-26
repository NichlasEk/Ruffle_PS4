# Ruffle_PS4

Standalone PlayStation 4 (OpenOrbis / GoldHEN) & Linux Flash (`.swf`) player powered by **[Ruffle](https://github.com/ruffle-rs/ruffle)** (`ruffle_core` + custom software rasterizer & 48 kHz audio mixer compiled via `wasm32-wasip1` → `wasm2c` → native PS4 AOT C).

> **Note:** This repository contains no copyrighted `.swf` games or third-party binaries. Supply your own `.swf` files.

## Features
- **Built-in PS4 `.swf` Launcher**: Automatically scans `/data/swf_games/` on the PS4 HDD.
- **1080p Triple-Buffered Video**: `sceVideoOut` DirectMemory output with L2-cache-friendly `640×360` Flash rendering (exact 3×3 integer upscale to `1920×1080`) and crisp `960×540` (2×2) UI.
- **48 kHz Stereo Audio**: Dedicated `libSceAudioOut` thread fed by a lock-decoupled stereo ring buffer.
- **In-Game Pause Menu (`L3 + R3`)**: Resume, change aspect ratio, return to the launcher, or exit to PS4 Home.
- **Software rendering**: Reuses unchanged frames and static backgrounds, draws common scanlines in native C and updates changed blocks in each PS4 scanout buffer.
- **Linux SDL2 Target**: Fast desktop testing and debugging with `RUFFLE_SCREENSHOT` support.

## DualShock 4 Controls
| Input | Action |
|---|---|
| **Left Stick / D-Pad** | Arrow Keys (Move / Aim / Duck) |
| **Right Stick** | Virtual Mouse Cursor (`L2` = slow precision) |
| **Cross (`X`)** | `S` (Jump) + Left Mouse Click |
| **Square (`□`) / `R1`** | `A` (Shoot / Action) |
| **Circle (`O`)** | `D` (Special / Grenade) + Right Mouse Click |
| **Triangle (`△`)** | `Space` |
| **`L1`** | Left Mouse Click |
| **`R2`** | `Enter` |
| **`OPTIONS`** | `Escape` |
| **`L3 + R3`** | Pause Menu |

## Aspect ratio

The default **Original** mode honors the movie's scaling rules. For full width, press **L3 + R3**, select **BILDFORMAT**, press **Cross** to switch to **16:9**, then press **Circle** to resume. Repeat to restore the previous scaling mode. The choice lasts for the current movie.

16:9 uses Ruffle's `ExactFit` stage transform. It stretches a 4:3 stage horizontally to fill the screen without cropping. The pointer uses the same viewport. Black borders drawn inside the SWF itself remain visible.

On Linux, use **F9** or launch with `RUFFLE_WIDESCREEN=1`.

## Building

### Prerequisites
- Rust toolchain with `wasm32-wasip1` target (`rustup target add wasm32-wasip1`)
- `wasm2c` from [WABT](https://github.com/WebAssembly/wabt) (in `PATH`, or pass `WASM2C=/path/to/wasm2c`)
- CMake, Ninja, Clang, and SDL2 (for Linux builds)
- [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain) (`OO_PS4_TOOLCHAIN`, default `/opt/openorbis/OpenOrbis/PS4Toolchain`)

### 1. Fetch Ruffle & Generate C Core
```bash
git clone --depth 1 https://github.com/ruffle-rs/ruffle third_party/ruffle
./tools/build-wasm.sh
```

Regenerate the WASM core after updating this port. Its imports include the native scanline functions in `runtime/raster.c`. See [EXPERIMENT.md](EXPERIMENT.md) for the Ruffle revision used in testing.

### 2. Build for Linux (optional)
```bash
cmake -S . -B build-linux -G Ninja
ninja -C build-linux
./build-linux/ruffle_linux path/to/game.swf
```

### 3. Build PS4 fPKG & Deploy
```bash
./tools/build-ps4.sh
./tools/build-ps4-pkg.sh
PS4_IP=<your-ps4-ip> ./tools/deploy-ps4.sh
```
Install `IV0000-RUFL00001_00-RUFFLEFLASHPS401.pkg` via GoldHEN Package Installer, then upload `.swf` files to `/data/swf_games/` via FTP (port `2121`).

## Performance and regression tests

From the repository root, after building the Linux player and generating the core, run

```bash
./tests/check-native.sh
python3 tests/check-scenes.py
python3 tests/scenes.py
RUFFLE_BENCH_TICKS=180 ./build-linux/ruffle_linux build/scenes/layers.swf
```

The native tests use Clang, SSE2 and the address and undefined behavior sanitizers. The Python tests generate their own SWFs. The benchmark advances the movie in fixed 1/60 s steps with simulated audio consumption and no SDL presentation or sleeping. `tick_ms` includes the player, renderer and audio pump per step. `render_ms` averages only steps where Ruffle requested rendering. Set `RUFFLE_BENCH_HASH=1` for per-frame checksums. On PS4 the regular performance log is `/data/ruffle_ps4.log`.

## License
MIT License — see [LICENSE](LICENSE). Built on top of [Ruffle](https://github.com/ruffle-rs/ruffle) (MIT/Apache-2.0) and [WABT](https://github.com/WebAssembly/wabt) (Apache-2.0).
