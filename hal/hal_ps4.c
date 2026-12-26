#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <orbis/libkernel.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#include <orbis/Pad.h>
#include <orbis/VideoOut.h>
#include <orbis/AudioOut.h>
#include <orbis/SystemService.h>
#include "ruffle_host.h"
#include "scanout.h"

#define VO_WIDTH   1920
#define VO_HEIGHT  1080
#define VO_BUFFERS 3
#define VO_ALIGN   0x200000u

static int               g_vo_handle = -1;
static OrbisKernelEqueue g_vo_queue = 0;
static off_t             g_vo_dm_off = -1;
static void*             g_vo_base = NULL;
static uint32_t*         g_vo_scanout[VO_BUFFERS];
static size_t            g_vo_mem_size = 0;
static int64_t           g_vo_flips = 0;
static bool              g_vo_registered = false;

static int               g_pad_handle = -1;
static int32_t           g_user_id = -1;
static float             g_cur_x = RUFFLE_FB_W * 0.5f;
static float             g_cur_y = RUFFLE_FB_H * 0.5f;
static uint32_t          g_prev_buttons = 0;
static double            g_last_poll_ms = 0.0;
static char              g_current_label[160] = {0};

static uint32_t*         g_ui_fb = NULL; /* 960x540 BGRA for launcher & pause overlay */
static GameScanout       g_game;
static bool              g_have_game = false;
_Static_assert(VO_BUFFERS <= 8 && SCANOUT_WIDTH == VO_WIDTH && RUFFLE_GAME_H * 3 == VO_HEIGHT,
               "game scanout dimensions");

/* Dedicated audio thread for libSceAudioOut */
static int               g_audio_handle = -1;
static volatile bool     g_audio_running = false;
static pthread_t         g_audio_thread;
static bool              g_audio_started = false;

static void* ps4_audio_thread_fn(void* arg) {
    (void)arg;
    int16_t buf[1024 * 2];
    while (g_audio_running) {
        ruffle_engine_mix_audio(buf, 1024);
        sceAudioOutOutput(g_audio_handle, buf);
    }
    return NULL;
}

static void ps4_audio_init(void) {
    sceAudioOutInit();
    g_audio_handle = sceAudioOutOpen(ORBIS_USER_SERVICE_USER_ID_SYSTEM,
                                     ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
                                     0, 1024, 48000,
                                     ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    if (g_audio_handle >= 0) {
        g_audio_running = true;
        if (pthread_create(&g_audio_thread, NULL, ps4_audio_thread_fn, NULL) == 0) {
            g_audio_started = true;
        }
        ruffle_log("[PS4] libSceAudioOut 48kHz Stereo OK (handle=%d)", g_audio_handle);
    }
}

static void ps4_audio_shutdown(void) {
    g_audio_running = false;
    if (g_audio_started) {
        pthread_join(g_audio_thread, NULL);
        g_audio_started = false;
    }
    if (g_audio_handle >= 0) {
        sceAudioOutClose(g_audio_handle);
        g_audio_handle = -1;
    }
}

/* 5x7 bitmap font for Launcher & L3+R3 Pause Menu */
static void glyph_5x7(char c, uint8_t out[7]) {
    unsigned char uc = (unsigned char)c;
    if (uc >= 'a' && uc <= 'z') uc = (unsigned char)(uc - 'a' + 'A');
    memset(out, 0, 7);
    switch (uc) {
        case 'A': { static const uint8_t g[7]={0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(out,g,7); break; }
        case 'B': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; memcpy(out,g,7); break; }
        case 'C': { static const uint8_t g[7]={0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; memcpy(out,g,7); break; }
        case 'D': { static const uint8_t g[7]={0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}; memcpy(out,g,7); break; }
        case 'E': { static const uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}; memcpy(out,g,7); break; }
        case 'F': { static const uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}; memcpy(out,g,7); break; }
        case 'G': { static const uint8_t g[7]={0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}; memcpy(out,g,7); break; }
        case 'H': { static const uint8_t g[7]={0x11,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(out,g,7); break; }
        case 'I': { static const uint8_t g[7]={0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; memcpy(out,g,7); break; }
        case 'J': { static const uint8_t g[7]={0x07,0x02,0x02,0x02,0x02,0x12,0x0C}; memcpy(out,g,7); break; }
        case 'K': { static const uint8_t g[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; memcpy(out,g,7); break; }
        case 'L': { static const uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; memcpy(out,g,7); break; }
        case 'M': { static const uint8_t g[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; memcpy(out,g,7); break; }
        case 'N': { static const uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; memcpy(out,g,7); break; }
        case 'O': { static const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(out,g,7); break; }
        case 'P': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; memcpy(out,g,7); break; }
        case 'Q': { static const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}; memcpy(out,g,7); break; }
        case 'R': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; memcpy(out,g,7); break; }
        case 'S': { static const uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; memcpy(out,g,7); break; }
        case 'T': { static const uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(out,g,7); break; }
        case 'U': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(out,g,7); break; }
        case 'V': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; memcpy(out,g,7); break; }
        case 'W': { static const uint8_t g[7]={0x11,0x11,0x11,0x15,0x15,0x1B,0x11}; memcpy(out,g,7); break; }
        case 'X': { static const uint8_t g[7]={0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}; memcpy(out,g,7); break; }
        case 'Y': { static const uint8_t g[7]={0x11,0x11,0x0A,0x04,0x04,0x04,0x04}; memcpy(out,g,7); break; }
        case 'Z': { static const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}; memcpy(out,g,7); break; }
        case '0': { static const uint8_t g[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; memcpy(out,g,7); break; }
        case '1': { static const uint8_t g[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; memcpy(out,g,7); break; }
        case '2': { static const uint8_t g[7]={0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}; memcpy(out,g,7); break; }
        case '3': { static const uint8_t g[7]={0x0E,0x11,0x01,0x06,0x01,0x11,0x0E}; memcpy(out,g,7); break; }
        case '4': { static const uint8_t g[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; memcpy(out,g,7); break; }
        case '5': { static const uint8_t g[7]={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; memcpy(out,g,7); break; }
        case '6': { static const uint8_t g[7]={0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}; memcpy(out,g,7); break; }
        case '7': { static const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; memcpy(out,g,7); break; }
        case '8': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; memcpy(out,g,7); break; }
        case '9': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}; memcpy(out,g,7); break; }
        case '-': { static const uint8_t g[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; memcpy(out,g,7); break; }
        case '_': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x00,0x1F}; memcpy(out,g,7); break; }
        case ':': { static const uint8_t g[7]={0x00,0x04,0x04,0x00,0x04,0x04,0x00}; memcpy(out,g,7); break; }
        case '.': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}; memcpy(out,g,7); break; }
        case '/': { static const uint8_t g[7]={0x01,0x02,0x02,0x04,0x08,0x08,0x10}; memcpy(out,g,7); break; }
        case '(': { static const uint8_t g[7]={0x02,0x04,0x08,0x08,0x08,0x04,0x02}; memcpy(out,g,7); break; }
        case ')': { static const uint8_t g[7]={0x08,0x04,0x02,0x02,0x02,0x04,0x08}; memcpy(out,g,7); break; }
        case '>': { static const uint8_t g[7]={0x10,0x08,0x04,0x02,0x04,0x08,0x10}; memcpy(out,g,7); break; }
        case '!': { static const uint8_t g[7]={0x04,0x04,0x04,0x04,0x04,0x00,0x04}; memcpy(out,g,7); break; }
        case '+': { static const uint8_t g[7]={0x00,0x04,0x04,0x1F,0x04,0x04,0x00}; memcpy(out,g,7); break; }
        default: break;
    }
}

static void fb_fill_rect(uint32_t* fb, int x0, int y0, int w, int h, uint32_t col) {
    if (x0 < 0) { w += x0; x0 = 0; }
    if (y0 < 0) { h += y0; y0 = 0; }
    if (x0 + w > RUFFLE_FB_W) w = RUFFLE_FB_W - x0;
    if (y0 + h > RUFFLE_FB_H) h = RUFFLE_FB_H - y0;
    for (int y = y0; y < y0 + h; y++) {
        uint32_t* row = fb + (size_t)y * RUFFLE_FB_W;
        for (int x = x0; x < x0 + w; x++) row[x] = col;
    }
}

static void fb_draw_text(uint32_t* fb, int x, int y, const char* s, int scale, uint32_t col) {
    int cx = x;
    for (const char* p = s; *p; p++) {
        uint8_t g[7];
        glyph_5x7(*p, g);
        for (int r = 0; r < 7; r++) {
            for (int c = 0; c < 5; c++) {
                if (g[r] & (0x10 >> c)) {
                    fb_fill_rect(fb, cx + c * scale, y + r * scale, scale, scale, col);
                }
            }
        }
        cx += 6 * scale;
    }
}

static void draw_cursor_arrow(uint32_t* dst, int cx, int cy) {
    const int scale = 3;
    for (int sy = 0; sy < 16; sy++) {
        int sw = (sy < 12) ? (sy + 1) : (16 - sy);
        for (int sx = 0; sx < sw; sx++) {
            bool border = (sx == 0 || sx == sw - 1 || sy == 0 || sy == 15);
            uint32_t col = border ? 0xFF000000u : 0xFFFFFFFFu;
            for (int oy = 0; oy < scale; oy++) {
                int y = cy + sy * scale + oy;
                if (y < 0 || y >= VO_HEIGHT) continue;
                uint32_t* row = dst + (size_t)y * VO_WIDTH;
                for (int ox = 0; ox < scale; ox++) {
                    int x = cx + sx * scale + ox;
                    if (x >= 0 && x < VO_WIDTH) row[x] = col;
                }
            }
        }
    }
}

bool ruffle_plat_init(int width, int height) {
    (void)width; (void)height;
    const size_t img_size = (size_t)VO_WIDTH * VO_HEIGHT * 4u;
    g_vo_mem_size = (img_size * VO_BUFFERS + VO_ALIGN - 1u) & ~((size_t)VO_ALIGN - 1u);

    g_vo_handle = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, NULL);
    if (g_vo_handle < 0) return false;
    if (sceKernelCreateEqueue(&g_vo_queue, "ruffle-flips") < 0 ||
        sceVideoOutAddFlipEvent(g_vo_queue, g_vo_handle, NULL) < 0 ||
        sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), g_vo_mem_size,
                                      VO_ALIGN, 3, &g_vo_dm_off) < 0 ||
        sceKernelMapDirectMemory(&g_vo_base, g_vo_mem_size, 0x33, 0, g_vo_dm_off, VO_ALIGN) < 0) {
        return false;
    }
    memset(g_vo_base, 0, g_vo_mem_size);
    void* ptrs[VO_BUFFERS];
    for (int i = 0; i < VO_BUFFERS; i++) {
        g_vo_scanout[i] = (uint32_t*)((uint8_t*)g_vo_base + (size_t)i * img_size);
        ptrs[i] = g_vo_scanout[i];
    }
    OrbisVideoOutBufferAttribute attr;
    sceVideoOutSetBufferAttribute(&attr, 0x80000000u, 1, 0, VO_WIDTH, VO_HEIGHT, VO_WIDTH);
    if (sceVideoOutRegisterBuffers(g_vo_handle, 0, ptrs, VO_BUFFERS, &attr) < 0) return false;
    g_vo_registered = true;
    sceVideoOutSetFlipRate(g_vo_handle, 0);

    g_ui_fb = (uint32_t*)calloc((size_t)RUFFLE_FB_W * RUFFLE_FB_H, sizeof(uint32_t));

    sceUserServiceInitialize(NULL);
    sceUserServiceGetInitialUser(&g_user_id);
    scePadInit();
    g_pad_handle = scePadOpen(g_user_id, 0, 0, NULL);
    ps4_audio_init();
    ruffle_log("[PS4] 1080p sceVideoOut + DS4 + AudioOut initialized OK!");
    return true;
}

void ruffle_plat_shutdown(void) {
    ps4_audio_shutdown();
    if (g_pad_handle >= 0) scePadClose(g_pad_handle);
    if (g_vo_registered) sceVideoOutUnregisterBuffers(g_vo_handle, 0);
    if (g_vo_handle >= 0) sceVideoOutClose(g_vo_handle);
    if (g_vo_queue) sceKernelDeleteEqueue(g_vo_queue);
    if (g_vo_base) sceKernelMunmap(g_vo_base, g_vo_mem_size);
    if (g_vo_dm_off >= 0) sceKernelReleaseDirectMemory(g_vo_dm_off, g_vo_mem_size);
    free(g_ui_fb);
}

void ruffle_plat_present(const uint32_t* bgra_fb, int w, int h) {
    if (!g_vo_registered || !bgra_fb) return;
    int cx = (int)(g_cur_x * 2.0f);
    int cy = (int)(g_cur_y * 2.0f);
    // Wait until the display has advanced past this buffer's previous flip.
    // Fast cursor-only frames can otherwise lap the display.
    if (g_vo_flips >= VO_BUFFERS) {
        OrbisVideoOutFlipStatus status;
        while (sceVideoOutGetFlipStatus(g_vo_handle, &status) == 0 &&
               status.flipArg <= g_vo_flips - VO_BUFFERS) {
            OrbisKernelEvent event;
            OrbisKernelUseconds timeout = 25000;
            int32_t count;
            if (sceKernelWaitEqueue(g_vo_queue, &event, 1, &count, &timeout) < 0) return;
        }
    }

    int idx = (int)(g_vo_flips % VO_BUFFERS);
    uint32_t* dst = g_vo_scanout[idx];

    if (w == RUFFLE_FB_W && h == RUFFLE_FB_H) {
        g_game.valid &= ~(1u << idx);
        /* Exact 2x2 upscale (960x540 -> 1920x1080), sequential L1->WC_GARLIC row writes */
        static uint64_t row_buf2[RUFFLE_FB_W];
        for (int sy = 0; sy < RUFFLE_FB_H; sy++) {
            const uint32_t* s = bgra_fb + (size_t)sy * RUFFLE_FB_W;
            for (int sx = 0; sx < RUFFLE_FB_W; sx++) {
                uint64_t c = (uint64_t)s[sx];
                row_buf2[sx] = c | (c << 32);
            }
            uint32_t* d0 = dst + (size_t)(sy * 2) * VO_WIDTH;
            uint32_t* d1 = d0 + VO_WIDTH;
            memcpy(d0, row_buf2, sizeof(row_buf2));
            memcpy(d1, row_buf2, sizeof(row_buf2));
        }
    } else if (w == RUFFLE_GAME_W && h == RUFFLE_GAME_H) {
        update_scanout(&g_game, idx, dst, bgra_fb, cx, cy);
        g_have_game = true;
    } else {
        return;
    }
    draw_cursor_arrow(dst, cx, cy);
    if (sceVideoOutSubmitFlip(g_vo_handle, idx, ORBIS_VIDEO_OUT_FLIP_VSYNC, g_vo_flips) >= 0)
        g_vo_flips++;
}

static bool ps4_run_pause_menu(void) {
    if (!g_ui_fb) return true;
    const char* items[] = {
        "FORTSATT SPEL",
        NULL,
        "ATERVAND TILL HUVUDMENY",
        "AVSLUTA TILL PS4-MENY",
    };
    const int count = sizeof(items) / sizeof(items[0]);
    int sel = 0;
    uint32_t prev_btn = ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3;
    bool released = false;
    double last_move = 0.0;
    bool keep_running = true;

    for (;;) {
        items[1] = ruffle_engine_widescreen() ? "BILDFORMAT: 16:9" : "BILDFORMAT: ORIGINAL";
        if (g_have_game) {
            for (int y = 0; y < RUFFLE_FB_H; y++) {
                int sy = (y * RUFFLE_GAME_H) / RUFFLE_FB_H;
                const uint32_t* srow = g_game.previous + (size_t)sy * (size_t)RUFFLE_GAME_W;
                uint32_t* drow = g_ui_fb + (size_t)y * RUFFLE_FB_W;
                for (int x = 0; x < RUFFLE_FB_W; x++) {
                    int sx = (x * RUFFLE_GAME_W) / RUFFLE_FB_W;
                    uint32_t c = srow[sx];
                    uint32_t r = ((c >> 16) & 0xFFu) >> 2;
                    uint32_t g = ((c >>  8) & 0xFFu) >> 2;
                    uint32_t b = ( c        & 0xFFu) >> 2;
                    drow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
                }
            }
        } else {
            fb_fill_rect(g_ui_fb, 0, 0, RUFFLE_FB_W, RUFFLE_FB_H, 0xFF0A101Cu);
        }

        const int bx = 180, by = 110, bw = 600, bh = 320;
        fb_fill_rect(g_ui_fb, bx - 3, by - 3, bw + 6, bh + 6, 0xFFFF8822u);
        fb_fill_rect(g_ui_fb, bx, by, bw, bh, 0xFF141824u);
        fb_fill_rect(g_ui_fb, bx, by + 62, bw, 2, 0xFF384868u);

        fb_draw_text(g_ui_fb, bx + 24, by + 16, "RUFFLE PAUSMENY (L3+R3)", 3, 0xFFFF8822u);
        if (g_current_label[0]) {
            fb_draw_text(g_ui_fb, bx + 24, by + 74, g_current_label, 2, 0xFF98B8E8u);
        }

        for (int i = 0; i < count; i++) {
            int ry = by + 106 + i * 44;
            bool is_sel = (i == sel);
            if (is_sel) {
                fb_fill_rect(g_ui_fb, bx + 20, ry - 6, bw - 40, 36, 0xFF284878u);
                fb_fill_rect(g_ui_fb, bx + 20, ry - 6, 6, 36, 0xFFFF8822u);
                fb_draw_text(g_ui_fb, bx + 36, ry + 4, ">", 2, 0xFFFF8822u);
            }
            fb_draw_text(g_ui_fb, bx + 62, ry + 4, items[i], 2, is_sel ? 0xFFFFE870u : 0xFFE0E8F0u);
        }

        fb_draw_text(g_ui_fb, bx + 24, by + bh - 28, "UPP/NER: VALJ   X: BEKRAFTA   O: FORTSATT", 2, 0xFFD0DCE8u);
        ruffle_plat_present(g_ui_fb, RUFFLE_FB_W, RUFFLE_FB_H);

        OrbisPadData pad;
        memset(&pad, 0, sizeof(pad));
        if (g_pad_handle >= 0 && scePadReadState(g_pad_handle, &pad) == 0 && pad.connected) {
            uint32_t cur = pad.buttons;
            int ly = (int)pad.leftStick.y - 128;
            if (ly < -50) cur |= ORBIS_PAD_BUTTON_UP;
            if (ly >  50) cur |= ORBIS_PAD_BUTTON_DOWN;
            if ((cur & (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3)) == 0) released = true;
            uint32_t pressed = cur & ~prev_btn;
            double now = ruffle_plat_now_ms();
            if ((pressed & ORBIS_PAD_BUTTON_UP) || ((cur & ORBIS_PAD_BUTTON_UP) && now - last_move > 180.0)) {
                sel = (sel - 1 + count) % count; last_move = now;
            } else if ((pressed & ORBIS_PAD_BUTTON_DOWN) || ((cur & ORBIS_PAD_BUTTON_DOWN) && now - last_move > 180.0)) {
                sel = (sel + 1) % count; last_move = now;
            } else if ((pressed & ORBIS_PAD_BUTTON_CIRCLE) ||
                       (released && (cur & (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3)) == (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3))) {
                break;
            } else if (pressed & ORBIS_PAD_BUTTON_CROSS) {
                if (sel == 0) break;
                if (sel == 1) ruffle_engine_toggle_widescreen();
                if (sel == 2) {
                    ps4_audio_shutdown();
                    sceSystemServiceLoadExec("/app0/eboot.bin", NULL);
                    _exit(0);
                }
                if (sel == 3) { keep_running = false; break; }
            }
            prev_btn = cur;
        }
        ruffle_plat_sleep_ms(16);
    }

    for (int i = 0; i < 30; i++) {
        OrbisPadData pad;
        memset(&pad, 0, sizeof(pad));
        if (g_pad_handle >= 0 && scePadReadState(g_pad_handle, &pad) == 0) {
            g_prev_buttons = pad.buttons;
            if ((pad.buttons & (ORBIS_PAD_BUTTON_CROSS | ORBIS_PAD_BUTTON_CIRCLE |
                                ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3)) == 0) break;
        }
        ruffle_plat_sleep_ms(16);
    }
    // Refresh the hit target at the current pointer after a scale change,
    // and request a game presentation even if the movie is stopped.
    if (keep_running) {
        ruffle_engine_mouse_move((double)g_cur_x * RUFFLE_GAME_W / RUFFLE_FB_W,
                                 (double)g_cur_y * RUFFLE_GAME_H / RUFFLE_FB_H);
    }
    g_last_poll_ms = ruffle_plat_now_ms();
    return keep_running;
}

static float stick_curve(uint8_t raw) {
    float v = ((float)raw - 128.0f) / 128.0f;
    if (fabsf(v) < 0.14f) return 0.0f;
    float s = (v < 0.0f) ? -1.0f : 1.0f;
    float m = (fabsf(v) - 0.14f) / 0.86f;
    if (m > 1.0f) m = 1.0f;
    return s * (m * m * 0.8f + m * 0.2f);
}

bool ruffle_plat_poll_events(void) {
    if (g_pad_handle < 0) return true;
    double now = ruffle_plat_now_ms();
    float dt = (g_last_poll_ms > 0.0) ? (float)((now - g_last_poll_ms) / 1000.0) : (1.0f / 60.0f);
    if (dt > 0.1f) dt = 0.1f;
    g_last_poll_ms = now;

    OrbisPadData pad;
    if (scePadReadState(g_pad_handle, &pad) != 0 || !pad.connected) return true;

    uint32_t cur = pad.buttons;
    bool combo_now  = (cur & (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3)) == (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3);
    bool combo_prev = (g_prev_buttons & (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3)) == (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3);
    if (combo_now && !combo_prev) {
        return ps4_run_pause_menu();
    }

    float rx = stick_curve(pad.rightStick.x);
    float ry = stick_curve(pad.rightStick.y);
    float speed = (cur & ORBIS_PAD_BUTTON_L2) ? 140.0f : 420.0f;
    const double mx_scale = (double)RUFFLE_GAME_W / (double)RUFFLE_FB_W;
    const double my_scale = (double)RUFFLE_GAME_H / (double)RUFFLE_FB_H;
    if (rx != 0.0f || ry != 0.0f) {
        g_cur_x += rx * speed * dt;
        g_cur_y += ry * speed * dt;
        if (g_cur_x < 0) g_cur_x = 0;
        if (g_cur_y < 0) g_cur_y = 0;
        if (g_cur_x >= RUFFLE_FB_W) g_cur_x = RUFFLE_FB_W - 1;
        if (g_cur_y >= RUFFLE_FB_H) g_cur_y = RUFFLE_FB_H - 1;
        ruffle_engine_mouse_move((double)g_cur_x * mx_scale, (double)g_cur_y * my_scale);
    }

    bool lmb_now  = (cur & (ORBIS_PAD_BUTTON_CROSS | ORBIS_PAD_BUTTON_L1)) != 0;
    bool lmb_prev = (g_prev_buttons & (ORBIS_PAD_BUTTON_CROSS | ORBIS_PAD_BUTTON_L1)) != 0;
    if (lmb_now != lmb_prev) {
        ruffle_engine_mouse_button((double)g_cur_x * mx_scale, (double)g_cur_y * my_scale, 0, lmb_now ? 1 : 0);
    }
    bool rmb_now  = (cur & ORBIS_PAD_BUTTON_CIRCLE) != 0;
    bool rmb_prev = (g_prev_buttons & ORBIS_PAD_BUTTON_CIRCLE) != 0;
    if (rmb_now != rmb_prev) {
        ruffle_engine_mouse_button((double)g_cur_x * mx_scale, (double)g_cur_y * my_scale, 2, rmb_now ? 1 : 0);
    }

    if (pad.leftStick.x < 80)  cur |= ORBIS_PAD_BUTTON_LEFT;
    if (pad.leftStick.x > 176) cur |= ORBIS_PAD_BUTTON_RIGHT;
    if (pad.leftStick.y < 80)  cur |= ORBIS_PAD_BUTTON_UP;
    if (pad.leftStick.y > 176) cur |= ORBIS_PAD_BUTTON_DOWN;

    uint32_t changed = cur ^ g_prev_buttons;
    g_prev_buttons = cur;

    static const struct { uint32_t mask; uint32_t kc; } kmap[] = {
        { ORBIS_PAD_BUTTON_LEFT,     37 }, /* ArrowLeft */
        { ORBIS_PAD_BUTTON_UP,       38 }, /* ArrowUp */
        { ORBIS_PAD_BUTTON_RIGHT,    39 }, /* ArrowRight */
        { ORBIS_PAD_BUTTON_DOWN,     40 }, /* ArrowDown */
        { ORBIS_PAD_BUTTON_SQUARE,   65 }, /* A (shoot in Alien Hominid / Flash games) */
        { ORBIS_PAD_BUTTON_R1,       65 }, /* A (shoot with R1 too) */
        { ORBIS_PAD_BUTTON_CROSS,    83 }, /* S (jump in Alien Hominid) */
        { ORBIS_PAD_BUTTON_CIRCLE,   68 }, /* D (grenade / special) */
        { ORBIS_PAD_BUTTON_TRIANGLE, 32 }, /* Space */
        { ORBIS_PAD_BUTTON_R2,       13 }, /* Enter */
        { ORBIS_PAD_BUTTON_OPTIONS,  27 }, /* Escape */
    };
    for (size_t i = 0; i < sizeof(kmap) / sizeof(kmap[0]); i++) {
        if (changed & kmap[i].mask) {
            ruffle_engine_key(kmap[i].kc, (cur & kmap[i].mask) ? 1 : 0);
        }
    }
    return true;
}

typedef struct {
    char file[256];
    char label[160];
} swf_entry_t;

static int cmp_swf(const void* a, const void* b) {
    return strcmp(((const swf_entry_t*)a)->file, ((const swf_entry_t*)b)->file);
}

bool ruffle_plat_pick_swf(const char* swf_dir, char* out_path, size_t path_sz) {
    if (!g_ui_fb) return false;
    mkdir(swf_dir, 0777);

    swf_entry_t items[128];
    int count = 0;
    DIR* d = opendir(swf_dir);
    if (d) {
        struct dirent* de;
        while ((de = readdir(d)) != NULL && count < 128) {
            size_t n = strlen(de->d_name);
            if (n > 4 && strcasecmp(de->d_name + n - 4, ".swf") == 0) {
                snprintf(items[count].file, sizeof(items[count].file), "%s", de->d_name);
                size_t j = 0;
                for (size_t i = 0; i + 4 < n && j + 1 < sizeof(items[count].label); i++) {
                    char c = de->d_name[i];
                    items[count].label[j++] = (c == '_' || c == '-') ? ' ' : (char)toupper((unsigned char)c);
                }
                items[count].label[j] = '\0';
                count++;
            }
        }
        closedir(d);
    }
    if (count > 1) qsort(items, (size_t)count, sizeof(swf_entry_t), cmp_swf);
    ruffle_log("[LAUNCHER] Found %d SWF file(s) in %s", count, swf_dir);

    int sel = 0, scroll = 0;
    const int max_vis = 9;
    uint32_t prev_btn = 0;
    double last_move = 0.0;

    for (;;) {
        for (int y = 0; y < RUFFLE_FB_H; y++) {
            uint32_t r = (uint32_t)(24 + (y * 16) / RUFFLE_FB_H);
            uint32_t g = (uint32_t)(16 + (y * 12) / RUFFLE_FB_H);
            uint32_t b = (uint32_t)(34 + (y * 22) / RUFFLE_FB_H);
            uint32_t col = 0xFF000000u | (r << 16) | (g << 8) | b;
            uint32_t* row = g_ui_fb + (size_t)y * RUFFLE_FB_W;
            for (int x = 0; x < RUFFLE_FB_W; x++) row[x] = col;
        }

        fb_fill_rect(g_ui_fb, 0, 0, RUFFLE_FB_W, 64, 0xFF141824u);
        fb_fill_rect(g_ui_fb, 0, 64, RUFFLE_FB_W, 3, 0xFFFF8822u);
        fb_draw_text(g_ui_fb, 36, 20, "RUFFLE FLASH PLAYER - PS4", 3, 0xFFFFFFFFu);

        char sub[128];
        if (count == 0) {
            snprintf(sub, sizeof(sub), "INGA .SWF HITTADES I %s", swf_dir);
            fb_draw_text(g_ui_fb, 36, 120, sub, 2, 0xFFFF8866u);
            fb_draw_text(g_ui_fb, 36, 160, "LADDA UPP .SWF-FILER VIA FTP TILL /DATA/SWF_GAMES/", 2, 0xFFD0DCE8u);
        } else {
            snprintf(sub, sizeof(sub), "%d FLASH-SPEL I %s", count, swf_dir);
            fb_draw_text(g_ui_fb, 36, 78, sub, 2, 0xFF98B8E8u);
            if (sel < scroll) scroll = sel;
            if (sel >= scroll + max_vis) scroll = sel - max_vis + 1;
            for (int i = 0; i < max_vis && (scroll + i) < count; i++) {
                int idx = scroll + i;
                int ry = 112 + i * 38;
                bool is_sel = (idx == sel);
                if (is_sel) {
                    fb_fill_rect(g_ui_fb, 32, ry - 4, RUFFLE_FB_W - 64, 32, 0xFF284878u);
                    fb_fill_rect(g_ui_fb, 32, ry - 4, 6, 32, 0xFFFF8822u);
                    fb_draw_text(g_ui_fb, 46, ry + 4, ">", 2, 0xFFFF8822u);
                }
                fb_draw_text(g_ui_fb, 72, ry + 4, items[idx].label, 2, is_sel ? 0xFFFFE870u : 0xFFE0E8F0u);
            }
        }

        fb_fill_rect(g_ui_fb, 0, RUFFLE_FB_H - 48, RUFFLE_FB_W, 48, 0xFF141824u);
        fb_draw_text(g_ui_fb, 36, RUFFLE_FB_H - 30, "UPP/NER: VALJ   X: STARTA   L3+R3: PAUSMENY", 2, 0xFFD0DCE8u);
        ruffle_plat_present(g_ui_fb, RUFFLE_FB_W, RUFFLE_FB_H);

        OrbisPadData pad;
        memset(&pad, 0, sizeof(pad));
        if (g_pad_handle >= 0 && scePadReadState(g_pad_handle, &pad) == 0 && pad.connected) {
            uint32_t cur = pad.buttons;
            int ly = (int)pad.leftStick.y - 128;
            if (ly < -50) cur |= ORBIS_PAD_BUTTON_UP;
            if (ly >  50) cur |= ORBIS_PAD_BUTTON_DOWN;
            uint32_t pressed = cur & ~prev_btn;
            double now = ruffle_plat_now_ms();
            if (count > 0) {
                if ((pressed & ORBIS_PAD_BUTTON_UP) || ((cur & ORBIS_PAD_BUTTON_UP) && now - last_move > 180.0)) {
                    sel = (sel - 1 + count) % count; last_move = now;
                } else if ((pressed & ORBIS_PAD_BUTTON_DOWN) || ((cur & ORBIS_PAD_BUTTON_DOWN) && now - last_move > 180.0)) {
                    sel = (sel + 1) % count; last_move = now;
                } else if (pressed & ORBIS_PAD_BUTTON_CROSS) {
                    fb_fill_rect(g_ui_fb, 0, 0, RUFFLE_FB_W, RUFFLE_FB_H, 0xFF101420u);
                    fb_draw_text(g_ui_fb, 36, 220, "LADDAR FLASH-SPEL...", 3, 0xFFFF8822u);
                    fb_draw_text(g_ui_fb, 36, 260, items[sel].label, 2, 0xFFFFFFFFu);
                    ruffle_plat_present(g_ui_fb, RUFFLE_FB_W, RUFFLE_FB_H);
                    snprintf(out_path, path_sz, "%s/%s", swf_dir, items[sel].file);
                    snprintf(g_current_label, sizeof(g_current_label), "%s", items[sel].label);
                    return true;
                }
            }
            prev_btn = cur;
        }
        ruffle_plat_sleep_ms(16);
    }
}

double ruffle_plat_now_ms(void) {
    // OpenOrbis time.h defines CLOCK_MONOTONIC as 1, which Orbis
    // interprets as virtual CPU time. Use elapsed microseconds instead.
    return (double)sceKernelGetProcessTime() * 0.001;
}

void ruffle_plat_sleep_ms(int ms) {
    if (ms > 0) sceKernelUsleep((uint32_t)ms * 1000);
}
