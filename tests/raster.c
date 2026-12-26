// Differential checks for native spans with deliberately unaligned RGBA data.
#include "raster.h"
#include <assert.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

static jmp_buf trap;
void wasm_rt_trap(wasm_rt_trap_t code) {
    assert(code == WASM_RT_TRAP_OOB);
    longjmp(trap, 1);
}

static u32 blend(u32 d, u32 s) {
    u32 a = s >> 24;
    if (a == 255) return s;
    if (!a) return d;
    u32 color = 0xff000000;
    for (int shift = 0; shift <= 16; shift += 8) {
        u32 src = (s >> shift) & 255;
        u32 dst = (d >> shift) & 255;
        color |= ((src * a + dst * (255 - a)) >> 8) << shift;
    }
    return color;
}

static int sample(float coord, int n, int repeat) {
    if (repeat) {
        coord = fmodf(coord, 1);
        if (coord < 0) coord += 1;
    }
    int index = (int)(coord * n);
    return index < 0 ? 0 : index >= n ? n - 1 : index;
}

int main(void) {
    enum { N = 640, W = 19, H = 11, LUT = N * 4, TINT = LUT + 1024, TEX = TINT + 17 };
    u32 data[N + 256 + W * H + 5] = {0};
    uint8_t* src = (uint8_t*)data + TEX;
    u32* lut = data + N;
    wasm_rt_memory_t mem = {.data = (uint8_t*)data, .size = sizeof(data)};
    struct w2c_raster host = {.memory = &mem};
    u32 ref[N] = {0};

    for (u32 a = 0; a <= 255; ++a) {
        u32 color = (a << 24) | ((a * 1234567u) & 0xffffff);
        lut[a] = color;
        w2c_raster_solid(&host, 0, N, color);
        for (int x = 0; x < N; ++x) ref[x] = blend(ref[x], color);
        assert(!memcmp(ref, data, sizeof(ref)));
    }
    for (int i = 0; i < W * H * 4; ++i) src[i] = (uint8_t)(i * 41);
    for (int repeat = 0; repeat <= 1; ++repeat) {
        for (int k = -1; k <= 1; ++k) {
            float u = -1.02f, v = 0.75f, du = 0.0043f, dv = k * 0.013f;
            w2c_raster_bitmap(&host, 0, N, TEX, W, H, repeat, 0, u, v, du, dv);
            for (int x = 0; x < N; ++x, u += du, v += dv) {
                uint8_t* p = src + (sample(v, H, repeat) * W + sample(u, W, repeat)) * 4;
                u32 color = ((u32)p[3] << 24) | (p[0] << 16) | (p[1] << 8) | p[2];
                ref[x] = blend(ref[x], color);
            }
            assert(!memcmp(ref, data, sizeof(ref)));
        }
    }
    int16_t ct[] = {-355, 411, 0, 128, 180, -22, 400, 0};
    memcpy(mem.data + TINT, ct, sizeof(ct));
    w2c_raster_bitmap(&host, 0, N, TEX, W, H, 1, TINT, 0, 0, 0.125f, 0);
    for (int x = 0; x < N; ++x) {
        const uint8_t* p = src + 4 * sample(x * 0.125f, W, 1);
        u32 color = 0;
        int shifts[] = {16, 8, 0, 24};
        for (int i = 0; i < 4; ++i) {
            float c = p[i] * (ct[i] / 256.0f) + ct[i + 4];
            color |= (u32)fminf(255, fmaxf(0, c)) << shifts[i];
        }
        ref[x] = blend(ref[x], color);
    }
    assert(!memcmp(ref, data, sizeof(ref)));
    for (int radial = 0; radial <= 1; ++radial) {
        float u = -0.17f, v = 0.25f, du = radial ? 0.002f : 0.48f, dv = 0.0007f;
        w2c_raster_gradient(&host, 0, N, LUT, radial, u, v, du, dv);
        for (int x = 0; x < N; ++x, u += du, v += dv) {
            float dx = u * 2 - 1, dy = v * 2 - 1;
            int index = (int)(radial ? sqrtf(dx * dx + dy * dy) * 255 : u);
            u32 color = lut[index < 0 ? 0 : index > 255 ? 255 : index];
            ref[x] = radial ? blend(ref[x], color) : color;
        }
        assert(!memcmp(ref, data, sizeof(ref)));
    }
    if (!setjmp(trap)) {
        w2c_raster_solid(&host, sizeof(data) - 4, 2, 0);
        assert(0);
    }
    if (!setjmp(trap)) {
        w2c_raster_bitmap(&host, 0, 1, TEX, UINT32_MAX, UINT32_MAX, 0, 0, 0, 0, 0, 0);
        assert(0);
    }
    puts("raster OK");
}
