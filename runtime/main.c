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

static FILE* g_log_file = NULL;
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_wasm_mutex = PTHREAD_MUTEX_INITIALIZER;

static w2c_ruffle__core g_core;
static struct w2c_wasi__snapshot__preview1 g_wasi;
static bool g_core_ready = false;
static u32 g_audio_wasm_buf = 0;
static u32 g_audio_wasm_frames = 0;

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

void ruffle_engine_mouse_move(double x, double y) {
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

void ruffle_engine_mix_audio(int16_t* out_stereo, uint32_t frames) {
    if (!out_stereo || frames == 0) return;
    if (pthread_mutex_trylock(&g_wasm_mutex) != 0) {
        memset(out_stereo, 0, (size_t)frames * 4);
        return;
    }
    if (!g_core_ready) {
        pthread_mutex_unlock(&g_wasm_mutex);
        memset(out_stereo, 0, (size_t)frames * 4);
        return;
    }
    if (frames > g_audio_wasm_frames) {
        if (g_audio_wasm_buf) {
            w2c_ruffle__core_ps4_free(&g_core, g_audio_wasm_buf, g_audio_wasm_frames * 4);
        }
        g_audio_wasm_buf = w2c_ruffle__core_ps4_alloc(&g_core, frames * 4);
        g_audio_wasm_frames = g_audio_wasm_buf ? frames : 0;
    }
    if (g_audio_wasm_buf && (uint64_t)g_audio_wasm_buf + (uint64_t)frames * 4 <= g_core.w2c_memory.size) {
        w2c_ruffle__core_ps4_swf_mix_audio(&g_core, g_audio_wasm_buf, frames);
        memcpy(out_stereo, g_core.w2c_memory.data + g_audio_wasm_buf, (size_t)frames * 4);
    } else {
        memset(out_stereo, 0, (size_t)frames * 4);
    }
    pthread_mutex_unlock(&g_wasm_mutex);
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

    if (!ruffle_plat_init(RUFFLE_FB_W, RUFFLE_FB_H)) {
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
    wasm2c_ruffle__core_instantiate(&g_core, &g_wasi);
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

    int32_t rc = (int32_t)w2c_ruffle__core_ps4_swf_load(&g_core, wasm_swf, (u32)swf_size, RUFFLE_FB_W, RUFFLE_FB_H);
    w2c_ruffle__core_ps4_free(&g_core, wasm_swf, (u32)swf_size);
    if (rc != 0) {
        ruffle_log("[MAIN] ps4_swf_load failed with %d", rc);
        ruffle_plat_shutdown();
        return 1;
    }
    ruffle_log("[MAIN] SWF loaded OK! Entering 60 FPS loop.");

    pthread_mutex_lock(&g_wasm_mutex);
    g_core_ready = true;
    pthread_mutex_unlock(&g_wasm_mutex);

    uint32_t* host_fb = (uint32_t*)malloc((size_t)RUFFLE_FB_W * RUFFLE_FB_H * 4);
    double last_ms = ruffle_plat_now_ms();

    while (ruffle_plat_poll_events()) {
        double now = ruffle_plat_now_ms();
        double dt = now - last_ms;
        last_ms = now;
        if (dt < 1.0) dt = 1.0;
        if (dt > 50.0) dt = 50.0;

        pthread_mutex_lock(&g_wasm_mutex);
        w2c_ruffle__core_ps4_swf_tick(&g_core, dt);
        u32 fb_ptr = w2c_ruffle__core_ps4_swf_get_fb(&g_core);
        if (fb_ptr && (uint64_t)fb_ptr + (uint64_t)RUFFLE_FB_W * RUFFLE_FB_H * 4 <= g_core.w2c_memory.size) {
            memcpy(host_fb, g_core.w2c_memory.data + fb_ptr, (size_t)RUFFLE_FB_W * RUFFLE_FB_H * 4);
        }
        pthread_mutex_unlock(&g_wasm_mutex);

        ruffle_plat_present(host_fb, RUFFLE_FB_W, RUFFLE_FB_H);

        double frame_ms = ruffle_plat_now_ms() - now;
        if (frame_ms < 15.0) {
            ruffle_plat_sleep_ms((int)(16.0 - frame_ms));
        }
    }

    pthread_mutex_lock(&g_wasm_mutex);
    g_core_ready = false;
    pthread_mutex_unlock(&g_wasm_mutex);

    free(host_fb);
    ruffle_plat_shutdown();
    wasm2c_ruffle__core_free(&g_core);
    wasm_rt_free();
    return 0;
}
