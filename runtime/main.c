#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <pthread.h>
#include "ruffle_host.h"
#include "wasi_host.h"
#include "raster.h"

static FILE* g_log_file = NULL;
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_wasm_mutex = PTHREAD_MUTEX_INITIALIZER;

static w2c_ruffle__core g_core;
static struct w2c_raster g_raster = { .memory = &g_core.w2c_memory };
static struct w2c_wasi__snapshot__preview1 g_wasi;
static bool g_core_ready = false;
static u32 g_audio_wasm_buf = 0;
static u32 g_audio_wasm_frames = 0;

/* Ring buffer (16384 stereo frames @ 48 kHz = ~341 ms) decoupled from WASM mutex */
#define AUDIO_RING_FRAMES 16384u
#define AUDIO_RING_MASK   (AUDIO_RING_FRAMES - 1u)
#define AUDIO_TARGET_FILL 3072u /* ~64 ms buffered ahead */
static int16_t g_audio_ring[AUDIO_RING_FRAMES * 2];
static uint32_t g_audio_r = 0;
static uint32_t g_audio_w = 0;
static pthread_mutex_t g_audio_ring_mutex = PTHREAD_MUTEX_INITIALIZER;

void ruffle_log_open(const char* path) {
    if (!path || !path[0]) return;
    pthread_mutex_lock(&g_log_mutex);
    if (g_log_file) fclose(g_log_file);
    g_log_file = fopen(path, "w");
    pthread_mutex_unlock(&g_log_mutex);
}

void ruffle_log(const char* fmt, ...) {
    pthread_mutex_lock(&g_log_mutex);
    va_list ap;
    va_start(ap, fmt);
#ifndef __PS4__
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    va_start(ap, fmt);
#endif
    if (g_log_file) {
        vfprintf(g_log_file, fmt, ap);
        fputc('\n', g_log_file);
        fflush(g_log_file);
    }
    va_end(ap);
    pthread_mutex_unlock(&g_log_mutex);
}

static bool g_cursor_dirty = false;
static bool g_widescreen = false;

bool ruffle_engine_widescreen(void) {
    return g_widescreen;
}

void ruffle_engine_toggle_widescreen(void) {
    pthread_mutex_lock(&g_wasm_mutex);
    if (g_core_ready) {
        g_widescreen = !g_widescreen;
        w2c_ruffle__core_ps4_swf_set_widescreen(&g_core, g_widescreen);
        ruffle_log("[VIDEO] Aspect %s", g_widescreen ? "16:9" : "original");
    }
    pthread_mutex_unlock(&g_wasm_mutex);
}

void ruffle_engine_mouse_move(double x, double y) {
    g_cursor_dirty = true;
    pthread_mutex_lock(&g_wasm_mutex);
    if (g_core_ready) {
        w2c_ruffle__core_ps4_swf_mouse_move(&g_core, x, y);
    }
    pthread_mutex_unlock(&g_wasm_mutex);
}

void ruffle_engine_mouse_button(double x, double y, uint32_t btn, uint32_t down) {
    pthread_mutex_lock(&g_wasm_mutex);
    if (g_core_ready) {
        w2c_ruffle__core_ps4_swf_mouse_button(&g_core, x, y, btn, down);
    }
    pthread_mutex_unlock(&g_wasm_mutex);
}

void ruffle_engine_key(uint32_t code, uint32_t down) {
    pthread_mutex_lock(&g_wasm_mutex);
    if (g_core_ready) {
        w2c_ruffle__core_ps4_swf_key(&g_core, code, down);
    }
    pthread_mutex_unlock(&g_wasm_mutex);
}

/* Called on main thread while g_wasm_mutex is held */
static void pump_audio_locked(void) {
    if (!g_core_ready) return;
    pthread_mutex_lock(&g_audio_ring_mutex);
    uint32_t buffered = g_audio_w - g_audio_r;
    pthread_mutex_unlock(&g_audio_ring_mutex);
    if (buffered >= AUDIO_TARGET_FILL) return;

    uint32_t need = AUDIO_TARGET_FILL - buffered;
    if (need > 2048u) need = 2048u;

    if (need > g_audio_wasm_frames) {
        if (g_audio_wasm_buf) {
            w2c_ruffle__core_ps4_free(&g_core, g_audio_wasm_buf, g_audio_wasm_frames * 4);
        }
        u32 alloc_frames = 2048u;
        g_audio_wasm_buf = w2c_ruffle__core_ps4_alloc(&g_core, alloc_frames * 4);
        g_audio_wasm_frames = g_audio_wasm_buf ? alloc_frames : 0;
    }
    if (!g_audio_wasm_buf || (uint64_t)g_audio_wasm_buf + (uint64_t)need * 4 > g_core.w2c_memory.size) {
        return;
    }

    w2c_ruffle__core_ps4_swf_mix_audio(&g_core, g_audio_wasm_buf, need);
    const int16_t* src = (const int16_t*)(g_core.w2c_memory.data + g_audio_wasm_buf);

    pthread_mutex_lock(&g_audio_ring_mutex);
    uint32_t w = g_audio_w;
    for (uint32_t i = 0; i < need; i++) {
        uint32_t idx = (w + i) & AUDIO_RING_MASK;
        g_audio_ring[idx * 2]     = src[i * 2];
        g_audio_ring[idx * 2 + 1] = src[i * 2 + 1];
    }
    g_audio_w = w + need;
    pthread_mutex_unlock(&g_audio_ring_mutex);
}

void ruffle_engine_mix_audio(int16_t* out_stereo, uint32_t frames) {
    if (!out_stereo || frames == 0) return;
    pthread_mutex_lock(&g_audio_ring_mutex);
    uint32_t r = g_audio_r;
    uint32_t avail = g_audio_w - r;
    uint32_t take = (avail < frames) ? avail : frames;
    for (uint32_t i = 0; i < take; i++) {
        uint32_t idx = (r + i) & AUDIO_RING_MASK;
        out_stereo[i * 2]     = g_audio_ring[idx * 2];
        out_stereo[i * 2 + 1] = g_audio_ring[idx * 2 + 1];
    }
    g_audio_r = r + take;
    pthread_mutex_unlock(&g_audio_ring_mutex);

    if (take < frames) {
        memset(out_stereo + (size_t)take * 2, 0, (size_t)(frames - take) * 4);
    }
}

static uint8_t* read_entire_file(const char* path, size_t* out_size) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t* buf = (uint8_t*)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (n != (size_t)sz) { free(buf); return NULL; }
    *out_size = n;
    return buf;
}

int main(int argc, char** argv) {
#ifdef __PS4__
    ruffle_log_open("/data/ruffle_ps4.log");
#endif
    ruffle_log("[MAIN] Ruffle_PS4 starting...");

#ifndef __PS4__
    const char* count = getenv("RUFFLE_BENCH_TICKS");
    int bench_ticks = count ? atoi(count) : 0;
    bool hash_frames = getenv("RUFFLE_BENCH_HASH") != NULL;
    if (count && bench_ticks <= 0) return 1;
#else
    const int bench_ticks = 0;
#endif
    if (!bench_ticks && !ruffle_plat_init(RUFFLE_FB_W, RUFFLE_FB_H)) {
        ruffle_log("[MAIN] Platform init failed!");
        return 1;
    }

    char swf_path[512] = {0};
#ifdef __PS4__
    if (!ruffle_plat_pick_swf("/data/swf_games", swf_path, sizeof(swf_path))) {
        ruffle_log("[MAIN] No SWF selected, exiting.");
        ruffle_plat_shutdown();
        return 0;
    }
#else
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <file.swf>\n", argv[0]);
        ruffle_plat_shutdown();
        return 1;
    }
    snprintf(swf_path, sizeof(swf_path), "%s", argv[1]);
#endif

    ruffle_log("[MAIN] Loading SWF: %s", swf_path);
    size_t swf_size = 0;
    uint8_t* swf_bytes = read_entire_file(swf_path, &swf_size);
    if (!swf_bytes) {
        ruffle_log("[MAIN] Failed to read %s", swf_path);
        ruffle_plat_shutdown();
        return 1;
    }
    ruffle_log("[MAIN] Read %zu bytes", swf_size);

    wasm_rt_init();
    g_wasi.core = &g_core;
    wasm2c_ruffle__core_instantiate(&g_core, &g_raster, &g_wasi);
    w2c_ruffle__core_0x5Finitialize(&g_core);

    u32 wasm_swf = w2c_ruffle__core_ps4_alloc(&g_core, (u32)swf_size);
    if (!wasm_swf || (uint64_t)wasm_swf + swf_size > g_core.w2c_memory.size) {
        ruffle_log("[MAIN] Failed to allocate %zu bytes in WASM memory", swf_size);
        free(swf_bytes);
        ruffle_plat_shutdown();
        return 1;
    }
    memcpy(g_core.w2c_memory.data + wasm_swf, swf_bytes, swf_size);
    free(swf_bytes);

    int32_t rc = (int32_t)w2c_ruffle__core_ps4_swf_load(&g_core, wasm_swf, (u32)swf_size, RUFFLE_GAME_W, RUFFLE_GAME_H);
    w2c_ruffle__core_ps4_free(&g_core, wasm_swf, (u32)swf_size);
    if (rc != 0) {
        ruffle_log("[MAIN] ps4_swf_load failed with %d", rc);
        ruffle_plat_shutdown();
        return 1;
    }
    ruffle_log("[MAIN] SWF loaded OK (%dx%d)! Entering 60 FPS loop.", RUFFLE_GAME_W, RUFFLE_GAME_H);

    pthread_mutex_lock(&g_wasm_mutex);
    g_core_ready = true;
    pump_audio_locked();
    pthread_mutex_unlock(&g_wasm_mutex);

#ifndef __PS4__
    const char* wide = getenv("RUFFLE_WIDESCREEN");
    if (wide && !strcmp(wide, "1")) ruffle_engine_toggle_widescreen();
#endif
    double last_ms = ruffle_plat_now_ms();
    double perf_win_start = last_ms;
    double perf_tick_sum = 0.0, perf_tick_max = 0.0, perf_pres_sum = 0.0;
    double perf_avm_sum = 0.0, perf_ren_sum = 0.0;
    int perf_loops = 0, perf_rendered = 0, perf_presented = 0;
    bool first_frame = true;

    for (;;) {
        if (bench_ticks) {
            if (perf_loops == bench_ticks) break;
            // Consume exactly 1/60 s of stereo audio without a device thread.
            int16_t samples[800 * 2];
            ruffle_engine_mix_audio(samples, 800);
        } else if (!ruffle_plat_poll_events()) break;
        double now = ruffle_plat_now_ms();
        double dt = now - last_ms;
        last_ms = now;
        if (dt < 0.0) dt = 0.0;
        if (dt > 50.0) dt = 50.0;

        if (bench_ticks) dt = 1000.0 / 60.0;
        double t0 = ruffle_plat_now_ms();
        pthread_mutex_lock(&g_wasm_mutex);
        u32 rendered = w2c_ruffle__core_ps4_swf_tick(&g_core, dt);
        u32 avm_us = w2c_ruffle__core_ps4_swf_last_avm_us(&g_core);
        u32 ren_us = w2c_ruffle__core_ps4_swf_last_ren_us(&g_core);
        pump_audio_locked();
        // Acquire the framebuffer after audio and input, which can grow and
        // relocate WASM memory. Neither HAL may retain it past present().
        const uint32_t* pixels = NULL;
        if (rendered || first_frame || g_cursor_dirty) {
            u32 offset = w2c_ruffle__core_ps4_swf_get_fb(&g_core);
            size_t bytes = (size_t)RUFFLE_GAME_W * RUFFLE_GAME_H * sizeof(*pixels);
            if (offset && (uint64_t)offset + bytes <= g_core.w2c_memory.size) {
                pixels = (const uint32_t*)(g_core.w2c_memory.data + offset);
            }
        }
        double t1 = ruffle_plat_now_ms();

        double tick_ms = t1 - t0;
        perf_tick_sum += tick_ms;
        perf_avm_sum += (double)avm_us * 0.001;
        perf_ren_sum += (double)ren_us * 0.001;
        if (tick_ms > perf_tick_max) perf_tick_max = tick_ms;
        perf_loops++;

        if (rendered) perf_rendered++;
        g_cursor_dirty = false;
        first_frame = false;

#ifndef __PS4__
        if (bench_ticks) {
            if (hash_frames && pixels) {
                uint32_t hash = 2166136261u;
                for (size_t i = 0; i < RUFFLE_GAME_W * RUFFLE_GAME_H; ++i)
                    hash = (hash ^ pixels[i]) * 16777619u;
                printf("%d %08x\n", perf_loops, hash);
            }
            pthread_mutex_unlock(&g_wasm_mutex);
            continue;
        }
#endif
        if (pixels) {
            ruffle_plat_present(pixels, RUFFLE_GAME_W, RUFFLE_GAME_H);
            double t2 = ruffle_plat_now_ms();
            perf_pres_sum += (t2 - t1);
            perf_presented++;
        }
        pthread_mutex_unlock(&g_wasm_mutex);
        if (!pixels) {
            ruffle_plat_sleep_ms(2);
        }

        if (perf_loops >= 120 && now - perf_win_start >= 1000.0) {
            double win_ms = ruffle_plat_now_ms() - perf_win_start;
            double fps = (win_ms > 0.0) ? ((double)perf_rendered * 1000.0 / win_ms) : 0.0;
            ruffle_log("[PERF] fps=%.1f (%d/%d) tick=%.2fms (avm=%.2fms ren=%.2fms) max=%.2fms pres=%.2fms",
                       fps, perf_rendered, perf_loops,
                       perf_tick_sum / (double)perf_loops,
                       perf_avm_sum / (double)perf_loops,
                       perf_rendered > 0 ? perf_ren_sum / (double)perf_rendered : 0.0,
                       perf_tick_max,
                       perf_presented > 0 ? perf_pres_sum / (double)perf_presented : 0.0);
            perf_win_start = ruffle_plat_now_ms();
            perf_tick_sum = perf_tick_max = perf_pres_sum = perf_avm_sum = perf_ren_sum = 0.0;
            perf_loops = perf_rendered = perf_presented = 0;
        }

#ifndef __PS4__
        double frame_ms = ruffle_plat_now_ms() - now;
        if (frame_ms < 15.0) {
            ruffle_plat_sleep_ms((int)(16.0 - frame_ms));
        }
#endif
    }

    pthread_mutex_lock(&g_wasm_mutex);
    g_core_ready = false;
    pthread_mutex_unlock(&g_wasm_mutex);

#ifndef __PS4__
    if (bench_ticks) {
        printf("ticks=%d rendered=%d tick_ms=%.6f avm_ms=%.6f render_ms=%.6f\n",
               perf_loops, perf_rendered, perf_tick_sum / perf_loops,
               perf_avm_sum / perf_loops, perf_rendered ? perf_ren_sum / perf_rendered : 0);
    }
#endif
    ruffle_plat_shutdown();
    wasm2c_ruffle__core_free(&g_core);
    wasm_rt_free();
    return 0;
}
