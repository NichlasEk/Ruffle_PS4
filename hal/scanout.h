#pragma once
#include "ruffle_host.h"
#include <string.h>
#include <emmintrin.h>

// Never read from write-combined VideoOut memory. A changed block must reach
// every buffer as it rotates back into use. Keep one CPU copy for comparison
// and for the pause menu, independent of WASM memory growth.
#define BLOCK_PIXELS 64
#define BLOCKS_X (RUFFLE_GAME_W / BLOCK_PIXELS)
#define SCANOUT_WIDTH (RUFFLE_GAME_W * 3)
_Static_assert(RUFFLE_GAME_W % BLOCK_PIXELS == 0, "partial scanout block");

typedef struct {
    uint32_t previous[RUFFLE_GAME_H * RUFFLE_GAME_W];
    uint8_t dirty[RUFFLE_GAME_H][BLOCKS_X];
    uint8_t valid;
} GameScanout;

static inline void expand_block(uint32_t* dst, const uint32_t* src) {
    // VideoOut's base, row pitch and block stride are all 16-byte aligned.
    for (int x = 0; x < BLOCK_PIXELS; x += 4) {
        __m128i p = _mm_loadu_si128((const __m128i*)(src + x));
        __m128i a = _mm_shuffle_epi32(p, _MM_SHUFFLE(1, 0, 0, 0));
        __m128i b = _mm_shuffle_epi32(p, _MM_SHUFFLE(2, 2, 1, 1));
        __m128i c = _mm_shuffle_epi32(p, _MM_SHUFFLE(3, 3, 3, 2));
        for (int row = 0; row < 3; ++row) {
            __m128i* out = (__m128i*)(dst + row * SCANOUT_WIDTH + x * 3);
            _mm_stream_si128(out, a);
            _mm_stream_si128(out + 1, b);
            _mm_stream_si128(out + 2, c);
        }
    }
}

static inline void update_scanout(GameScanout* state, int index, uint32_t* dst,
                                  const uint32_t* src, int cursor_x, int cursor_y) {
    const uint8_t bit = 1u << index;
    const bool full = !(state->valid & bit);
    for (int y = 0; y < RUFFLE_GAME_H; ++y) {
        for (int block = 0; block < BLOCKS_X; ++block) {
            int x = block * BLOCK_PIXELS;
            int pos = y * RUFFLE_GAME_W + x;
            uint8_t* dirty = &state->dirty[y][block];
            if (memcmp(src + pos, state->previous + pos, BLOCK_PIXELS * 4)) {
                memcpy(state->previous + pos, src + pos, BLOCK_PIXELS * 4);
                *dirty = UINT8_MAX;
            }
            if (full || (*dirty & bit)) {
                expand_block(dst + y * 3 * SCANOUT_WIDTH + x * 3, src + pos);
                *dirty &= ~bit;
            }
        }
    }
    _mm_sfence(); // Complete streaming stores before drawing the cursor.
    state->valid |= bit;

    // The arrow is drawn directly on this buffer after scaling. Restore its
    // old footprint the next time we use this buffer, even on a static frame.
    for (int y = cursor_y / 3; y < RUFFLE_GAME_H && y * 3 < cursor_y + 48; ++y) {
        for (int b = cursor_x / (3 * BLOCK_PIXELS);
             b < BLOCKS_X && b * 3 * BLOCK_PIXELS < cursor_x + 48; ++b) {
            state->dirty[y][b] |= bit;
        }
    }
}
