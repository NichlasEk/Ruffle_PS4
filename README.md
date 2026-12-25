# Ruffle_PS4

PlayStation 4 (OpenOrbis / GoldHEN) & Linux Flash (`.swf`) Player powered by **Ruffle** (`ruffle_core` + software renderer compiled via `wasm32-unknown-unknown` → `wasm2c` → native PS4 AOT).

## Features
- Built-in PS4 multi-game `.swf` launcher scanning `/data/swf_games/`
- 1080p triple-buffered `sceVideoOut` (DirectMemory) with aspect-correct scaling
- DualShock 4 virtual mouse (Right Stick = cursor, L2 = slow precision, Cross/L1 = Left Click, Circle = Right Click, Left Stick/D-Pad = Arrow keys / WASD, Triangle = Space, Square/R1 = E, Options = Escape)
- In-game **L3 + R3** pause menu (Resume, Return to Main Menu, Exit to PS4 Home)
- 48 kHz Stereo S16 audio via `libSceAudioOut`
