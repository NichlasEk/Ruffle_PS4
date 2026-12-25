# Ruffle_PS4

Standalone PlayStation 4 (OpenOrbis / GoldHEN) & Linux Flash (`.swf`) player powered by **[Ruffle](https://github.com/ruffle-rs/ruffle)** (`ruffle_core` + custom software rasterizer & 48 kHz audio mixer compiled via `wasm32-wasip1` → `wasm2c` → native PS4 AOT C).

> **Note:** This repository contains no copyrighted `.swf` games or third-party binaries. Supply your own `.swf` files.

## Features
- **Built-in PS4 `.swf` Launcher**: Automatically scans `/data/swf_games/` on the PS4 HDD.
- **1080p Triple-Buffered Video**: `sceVideoOut` DirectMemory output with L2-cache-friendly `640×360` Flash rendering (exact 3×3 integer upscale to `1920×1080`) and crisp `960×540` (2×2) UI.
- **48 kHz Stereo Audio**: Dedicated `libSceAudioOut` thread fed by a lock-decoupled stereo ring buffer.
- **In-Game Pause Menu (`L3 + R3`)**: Resume, Return to Main Menu (reloads launcher), or Exit to PS4 Home.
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

## License
MIT License — see [LICENSE](LICENSE). Built on top of [Ruffle](https://github.com/ruffle-rs/ruffle) (MIT/Apache-2.0) and [WABT](https://github.com/WebAssembly/wabt) (Apache-2.0).
