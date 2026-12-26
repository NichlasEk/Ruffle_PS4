# Ruffle PS4 performance and aspect ratio, 2026-12-26

Test base was `41a149b` on `main` with Ruffle `3901ab5e47c4b2e0d42abd686c3efa995754fad6`, rustc 1.100.1, WABT 1.0.42 and Clang 23.1.7. The test machine used a Xeon E5-2697 v3 and RTX 4090. Both builds used 640×360, medium stage quality and 48 kHz stereo.

## PS4 binary under shadPS4

The 60 Hz `layers.swf` fixture moves three translucent, color-transformed bitmap layers over the screen. Generate it with `python3 tests/scenes.py`. Each run started from the launcher and used the same private Wayland display setup with dummy audio and a 4 GiB process group memory cap.

| Build | Completed log windows | Rendered frames | Rendered fps | Render time per frame |
|---|---:|---:|---:|---:|
| Original renderer and presenter, corrected timer | 4 | 480 | 34.2 | 27.28 ms |
| 01.01 | 15 | 904 | 59.9 | 9.16 ms |

These were separate runs of approximately 15 seconds of playback. The rate measures Ruffle renders. It divides total frames by the sum of each window's frame count divided by its logged fps. Render times are weighted by rendered frames. Each window covers at least one second and 120 loop iterations. The slower control took longer to complete each window. Exclude windows spanning a pause when comparing gameplay.

The control used the original generated core with the same elapsed-time source, delta floor and logging interval as 01.01. The installed OpenOrbis headers define `CLOCK_MONOTONIC` as 1, which the emulator treats as virtual CPU time. The previous loop also advanced the movie by at least 1 ms on every poll. That combination reported more than 200 fps on a 60 Hz fixture. The PS4 loop and WASI monotonic clock now use `sceKernelGetProcessTime`.

The staged eboot launched in shadPS4. On the 4:3 fixture, the pause menu switched from Original to 16:9 and back. The restored screenshot matched the original byte for byte. The 16:9 image filled the screen. Physical PS4 installation, controller feel, audio and performance remain unverified.

## Linux measurements

Both measurements used the same fixed-step harness, Clang `-O2 -march=btver2`, explicit WASM bounds checks (`-DWASM_RT_USE_MMAP=0`) and a single pinned CPU. The baseline uses the original generated core and both framebuffer copies. Values below are medians of five runs of 180 ticks, alternating build order. They include playback startup after movie load, logic, rendering when requested, audio mixing and framebuffer access. They exclude SDL presentation, sleeping and checksumming.

| Scene | Original ms/tick | Updated ms/tick |
|---|---:|---:|
| Moving bitmap | 8.116 | 0.706 |
| Tinted bitmap | 8.736 | 1.861 |
| Repeating texture | 5.288 | 0.912 |
| 220 moving gradient instances | 3.210 | 0.808 |
| Radial gradient | 2.248 | 1.033 |
| Linear gradient | 1.026 | 0.572 |
| Alpha fill | 1.053 | 0.271 |
| Sprite over static background | 2.237 | 0.129 |
| Ruffle heavy_tesselation | 8.920 | 2.344 |
| Ruffle masks | 3.100 | 0.087 |

Unchanged scenes benefit especially from frame reuse. The renderer compares handles, transforms and draw parameters and invalidates on texture upload or viewport change. It can reuse a stable prefix before masks or blend groups. Moving layers still exercise the scanline kernels. ActionScript, hit testing and tessellation can still dominate other movies.

## Checks

- `tests/check-native.sh` ran with AddressSanitizer and UndefinedBehaviorSanitizer. It checks native bitmap sampling, tinting, gradient lookup, alpha rounding, bounds checks, three-buffer rotation, UI overwrites and cursor cleanup against scalar results.
- `python3 tests/check-scenes.py` compared 120 frame hashes per generated movie against the baseline. All ten matched. It also checked every pixel of the 4:3 and stretched 16:9 screenshots. An SDL input test switched twice with F9.
- A separate 24-tick comparison ran all 157 Ruffle visual SWFs and seven AVM2 fixtures (graphics_gradients, bitmap_timeline, bitmapdata_copychannel, bitmapdata_draw, bitmapdata_fillrect, bitmapdata_setpixels and bitmapdata_draw_rotation). All 160 fixtures that completed had matching frame hashes. Four trapped in both builds. The shader_as_mask case reached unimplemented PixelBender support. The scale_rotation_cache, video/h264 and video/h264_multinalu cases reached unsupported wasm-bindgen calls. These comparisons check preservation of the port's output. They cannot establish full Flash compatibility.
- The package builder validated RUFL00001 version 01.01. The staged eboot matched the runtime eboot. For a hardware check, install locally, play a representative SWF, switch aspect twice, move the cursor across a stationary background, and compare the active-play windows in `/data/ruffle_ps4.log`.

## 01.02 local MP4 playback, 2026-12-26

A 206 MiB movie converted to SWF exhausted flexible memory while the PS4 executable was loading it under shadPS4. The emulator logged 448 MiB of flexible memory, with about 219 MiB free when the runtime requested another 337 MiB. The Linux benchmark alone missed this failure.

The PS4 movie tab now opens MP4s directly with AvPlayer. Its file callbacks use positional reads of at most 128 KiB per system call. Four NV12 video buffers feed the 1080p output. AudioOut pulls PCM at its own clock. Flash still needs a contiguous SWF, which the host now reads straight into WASM memory.

### Checks

- A single shadPS4 session started 16 local H.264/AAC inputs with 1080-line video at 14 to 60 fps. Each played for at least five seconds and returned to the launcher. A Flash fixture then started successfully. No audio underruns were logged in these short runs.
- The 430 MB input delivered its first frame in 66 ms. At 6.17 seconds the player had read 1.67 MB. The read counter includes repeated reads and seeks to the MP4 index.
- Separate runs checked pause, resume, 16:9, automatic return at the end of a 106-second clip, and recovery from an invalid MP4. The emulator used dummy audio and a 4 GiB process group memory cap. These checks cover decoder output and timing. Physical audio quality and firmware compatibility need console testing.
- `tests/check-native.sh` passed under ASan and UBSan, including padded NV12 strides, full and limited color ranges, viewport scaling, file discovery and resampling across packet boundaries. The ten SWF frame comparisons and both aspect checks in `tests/check-scenes.py` passed. The package validator passed all 28 checks.
