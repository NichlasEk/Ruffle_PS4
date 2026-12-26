// Exercise all three buffers, old cursor footprints and UI overwrites.
#include "scanout.h"
#include <assert.h>
#include <stdio.h>

static GameScanout state;
static uint32_t src[RUFFLE_GAME_W * RUFFLE_GAME_H];
_Alignas(16) static uint32_t video[3][SCANOUT_WIDTH * RUFFLE_GAME_H * 3];

int main(void) {
    for (int frame = 0; frame < 90; ++frame) {
        int idx = frame % 3;
        uint32_t* dst = video[idx];
        if (frame % 13 == 7) {
            memset(dst, 0x44, sizeof(video[idx]));
            state.valid &= ~(1u << idx);
            continue;
        }
        if (frame % 17 == 0) {
            for (size_t i = 0; i < sizeof(src)/sizeof(*src); ++i)
                src[i] = (uint32_t)i * 2654435761u + frame;
        } else if (frame % 5 == 0) {
            src[frame * 1223] ^= 0x00ff1223;
        }
        int cx = frame % 2 ? SCANOUT_WIDTH - 1 : (frame * 137) % SCANOUT_WIDTH;
        int cy = frame % 3 ? (frame * 53) % (RUFFLE_GAME_H * 3) : RUFFLE_GAME_H * 3 - 1;
        update_scanout(&state, idx, dst, src, cx, cy);
        assert(!memcmp(src, state.previous, sizeof(src)));
        for (int y = 0; y < RUFFLE_GAME_H * 3; ++y) {
            for (int x = 0; x < SCANOUT_WIDTH; ++x) {
                int i = y * SCANOUT_WIDTH + x;
                assert(dst[i] == src[y / 3 * RUFFLE_GAME_W + x / 3]);
                if (y >= cy && y < cy + 48 && x >= cx && x < cx + 48)
                    dst[i] = 0xffffffff;
            }
        }
    }
    puts("scanout OK");
}
