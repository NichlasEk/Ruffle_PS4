#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <SDL2/SDL.h>
#include "ruffle_host.h"

static SDL_Window*   g_win = NULL;
static SDL_Renderer* g_ren = NULL;
static SDL_Texture*  g_tex = NULL;
static SDL_AudioDeviceID g_audio_dev = 0;
static int g_frame_count = 0;

static void linux_audio_cb(void* userdata, Uint8* stream, int len) {
    (void)userdata;
    uint32_t frames = (uint32_t)(len / 4);
    ruffle_engine_mix_audio((int16_t*)stream, frames);
}

static uint32_t sdl_to_dom_key(SDL_Keycode sym) {
    if (sym >= 'a' && sym <= 'z') return (uint32_t)(sym - 'a' + 'A');
    if (sym >= '0' && sym <= '9') return (uint32_t)sym;
    switch (sym) {
        case SDLK_LEFT:   return 37;
        case SDLK_UP:     return 38;
        case SDLK_RIGHT:  return 39;
        case SDLK_DOWN:   return 40;
        case SDLK_SPACE:  return 32;
        case SDLK_RETURN: return 13;
        case SDLK_ESCAPE: return 27;
        default: return 0;
    }
}

bool ruffle_plat_init(int width, int height) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) != 0) {
        ruffle_log("[LINUX] SDL_Init failed: %s", SDL_GetError());
        return false;
    }
    g_win = SDL_CreateWindow("Ruffle_PS4 (Linux)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             width, height, SDL_WINDOW_RESIZABLE);
    if (!g_win) {
        ruffle_log("[LINUX] SDL_CreateWindow failed: %s", SDL_GetError());
        return false;
    }
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
    if (!g_ren) return false;
    g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, RUFFLE_GAME_W, RUFFLE_GAME_H);
    if (!g_tex) return false;

    SDL_AudioSpec want = {0}, have = {0};
    want.freq = 48000;
    want.format = AUDIO_S16LSB;
    want.channels = 2;
    want.samples = 1024;
    want.callback = linux_audio_cb;
    g_audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (g_audio_dev > 0) SDL_PauseAudioDevice(g_audio_dev, 0);
    return true;
}

void ruffle_plat_shutdown(void) {
    if (g_audio_dev > 0) SDL_CloseAudioDevice(g_audio_dev);
    if (g_tex) SDL_DestroyTexture(g_tex);
    if (g_ren) SDL_DestroyRenderer(g_ren);
    if (g_win) SDL_DestroyWindow(g_win);
    SDL_Quit();
}

bool ruffle_plat_pick_swf(const char* swf_dir, char* out_path, size_t path_sz) {
    (void)swf_dir; (void)out_path; (void)path_sz;
    return false;
}

static void mouse_position(int x, int y, double* mx, double* my) {
    int w, h;
    SDL_GetWindowSize(g_win, &w, &h);
    *mx = (double)x * RUFFLE_GAME_W / (w > 0 ? w : 1);
    *my = (double)y * RUFFLE_GAME_H / (h > 0 ? h : 1);
}

bool ruffle_plat_poll_events(void) {
    double mx, my;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_QUIT:
                return false;
            case SDL_MOUSEMOTION:
                mouse_position(ev.motion.x, ev.motion.y, &mx, &my);
                ruffle_engine_mouse_move(mx, my);
                break;
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP: {
                uint32_t btn = (ev.button.button == SDL_BUTTON_RIGHT) ? 2 :
                               (ev.button.button == SDL_BUTTON_MIDDLE) ? 1 : 0;
                mouse_position(ev.button.x, ev.button.y, &mx, &my);
                ruffle_engine_mouse_button(mx, my, btn,
                                           ev.type == SDL_MOUSEBUTTONDOWN ? 1 : 0);
                break;
            }
            case SDL_KEYDOWN:
            case SDL_KEYUP: {
                if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_q && (ev.key.keysym.mod & KMOD_CTRL)) {
                    return false;
                }
                if (ev.key.keysym.sym == SDLK_F9 && ev.type == SDL_KEYDOWN && !ev.key.repeat)
                    ruffle_engine_toggle_widescreen();
                uint32_t k = sdl_to_dom_key(ev.key.keysym.sym);
                if (k) ruffle_engine_key(k, ev.type == SDL_KEYDOWN ? 1 : 0);
                break;
            }
            default:
                break;
        }
    }
    return true;
}

void ruffle_plat_present(const uint32_t* bgra_fb, int w, int h) {
    if (!bgra_fb || !g_tex || !g_ren) return;
    g_frame_count++;
    const char* shot = getenv("RUFFLE_SCREENSHOT");
    int target = getenv("RUFFLE_SHOT_FRAME") ? atoi(getenv("RUFFLE_SHOT_FRAME")) : 15;
    if (shot && shot[0] && g_frame_count == target) {
        FILE* f = fopen(shot, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", w, h);
            for (int i = 0; i < w * h; i++) {
                uint32_t c = bgra_fb[i];
                fputc((c >> 16) & 0xFF, f);
                fputc((c >> 8) & 0xFF, f);
                fputc(c & 0xFF, f);
            }
            fclose(f);
            ruffle_log("[LINUX] Saved screenshot %s (%dx%d)", shot, w, h);
        }
        if (getenv("RUFFLE_QUIT_AFTER_SHOT")) exit(0);
    }
    SDL_UpdateTexture(g_tex, NULL, bgra_fb, w * 4);
    SDL_RenderClear(g_ren);
    SDL_RenderCopy(g_ren, g_tex, NULL, NULL);
    SDL_RenderPresent(g_ren);
}

double ruffle_plat_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

void ruffle_plat_sleep_ms(int ms) {
    if (ms > 0) SDL_Delay((Uint32)ms);
}
