#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define RUFFLE_FB_W 960
#define RUFFLE_FB_H 540
#define RUFFLE_GAME_W 640
#define RUFFLE_GAME_H 360

void ruffle_log_open(const char* path);
void ruffle_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

/* Platform HAL (Linux SDL2 / PS4 OpenOrbis) */
bool ruffle_plat_init(int width, int height);
void ruffle_plat_shutdown(void);
bool ruffle_plat_pick_swf(const char* swf_dir, char* out_path, size_t path_sz);
bool ruffle_plat_poll_events(void);
void ruffle_plat_present(const uint32_t* bgra_fb, int w, int h);
double ruffle_plat_now_ms(void);
void ruffle_plat_sleep_ms(int ms);

/* Engine bridge (implemented in runtime/main.c over wasm2c ruffle_core) */
bool ruffle_engine_widescreen(void);
void ruffle_engine_toggle_widescreen(void);
void ruffle_engine_mouse_move(double x, double y);
void ruffle_engine_mouse_button(double x, double y, uint32_t btn, uint32_t down);
void ruffle_engine_key(uint32_t code, uint32_t down);
void ruffle_engine_mix_audio(int16_t* out_stereo, uint32_t frames);
