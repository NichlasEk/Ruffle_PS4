// Normal-blend scanlines imported by sw_render.rs. Validate linear memory once
// per span instead of translating a WASM bounds check for every pixel access.
#include "raster.h"
#include <math.h>
#include <string.h>

static inline uint8_t* checked(struct w2c_raster* host, u32 offset, uint64_t pixels) {
    wasm_rt_memory_t* mem = host->memory;
    if (offset > mem->size || pixels > (mem->size - offset) / 4)
        wasm_rt_trap(WASM_RT_TRAP_OOB);
    return mem->data + offset;
}

static inline u32* words(struct w2c_raster* host, u32 offset, u32 count) {
    if (offset & 3) wasm_rt_trap(WASM_RT_TRAP_OOB);
    return (u32*)checked(host, offset, count);
}

// R and B occupy separate 16-bit lanes. Keep the software renderer's exact
// divide-by-256 rounding, including its special cases at alpha 0 and 255.
static inline u32 over(u32 dst, u32 src) {
    const u32 a = src >> 24;
    if (a == 255) return src;
    if (!a) return dst;
    const u32 inv = 255 - a;
    const u32 rb = (src & 0xff00ff) * a + (dst & 0xff00ff) * inv;
    const u32 g = (src & 0xff00) * a + (dst & 0xff00) * inv;
    return 0xff000000 | ((rb >> 8) & 0xff00ff) | ((g >> 8) & 0xff00);
}

void w2c_raster_solid(struct w2c_raster* host, u32 offset, u32 count, u32 argb) {
    u32* dst = words(host, offset, count);
    if ((argb >> 24) == 255) {
        for (u32 x = 0; x < count; ++x) dst[x] = argb;
    } else {
        for (u32 x = 0; x < count; ++x) dst[x] = over(dst[x], argb);
    }
}

static inline u32 clamp_index(float x, u32 size) {
    if (!(x > 0)) return 0; // includes NaN
    if (x >= (float)size) return size - 1;
    return (u32)x;
}

static inline u32 texel(const uint8_t* src, u32 index) {
    u32 rgba;
    memcpy(&rgba, src + (size_t)index * 4, sizeof(rgba));
    return (rgba & 0xff00ff00) | ((rgba & 0xff) << 16) | ((rgba >> 16) & 0xff);
}

// SWF multipliers are signed 8.8 fixed point. Clamp before the shift so
// negative channels have the same truncation semantics as Rust's float cast.
static inline u32 channel(uint8_t value, int16_t scale, int16_t add) {
    int adjusted = value * scale + add * 256;
    return adjusted <= 0 ? 0 : adjusted >= 255 * 256 ? 255 : (u32)adjusted >> 8;
}

void w2c_raster_bitmap(struct w2c_raster* host, u32 offset, u32 count, u32 texture,
                       u32 width, u32 height, u32 repeat, u32 tint, f32 u, f32 v, f32 du, f32 dv) {
    u32* dst = words(host, offset, count);
    if (!width || !height) wasm_rt_trap(WASM_RT_TRAP_OOB);
    const uint8_t* src = checked(host, texture, (uint64_t)width * height);
    // Advance sequentially to match the Rust sampler even on texel boundaries.
    if (tint) {
        const uint8_t* transform = checked(host, tint, 4);
        if (memcmp(host->tint, transform, sizeof(host->tint))) {
            memcpy(host->tint, transform, sizeof(host->tint));
            const int shift[4] = {16, 8, 0, 24};
            for (int c = 0; c < 4; ++c) {
                for (int i = 0; i < 256; ++i) {
                    host->channels[c][i] = channel(i, host->tint[c], host->tint[c + 4]) << shift[c];
                }
            }
        }
        for (u32 x = 0; x < count; ++x, u += du, v += dv) {
            u32 tx = clamp_index((repeat ? u - floorf(u) : u) * width, width);
            u32 ty = clamp_index((repeat ? v - floorf(v) : v) * height, height);
            const uint8_t* p = src + (size_t)(ty * width + tx) * 4;
            u32 argb = host->channels[0][p[0]] | host->channels[1][p[1]] |
                       host->channels[2][p[2]] | host->channels[3][p[3]];
            dst[x] = over(dst[x], argb);
        }
    } else if (dv == 0) {
        u32 row = clamp_index((repeat ? v - floorf(v) : v) * height, height) * width;
        for (u32 x = 0; x < count; ++x, u += du) {
            u32 tx = clamp_index((repeat ? u - floorf(u) : u) * width, width);
            dst[x] = over(dst[x], texel(src, row + tx));
        }
    } else {
        for (u32 x = 0; x < count; ++x, u += du, v += dv) {
            u32 tx = clamp_index((repeat ? u - floorf(u) : u) * width, width);
            u32 ty = clamp_index((repeat ? v - floorf(v) : v) * height, height);
            dst[x] = over(dst[x], texel(src, ty * width + tx));
        }
    }
}

void w2c_raster_gradient(struct w2c_raster* host, u32 offset, u32 count, u32 table,
                         u32 radial, f32 u, f32 v, f32 du, f32 dv) {
    u32* dst = words(host, offset, count);
    const u32* lut = words(host, table, 256);
    if (!radial) {
        // Opaque linear gradients already interpolate u in table coordinates.
        for (u32 x = 0; x < count; ++x, u += du)
            dst[x] = lut[clamp_index(u, 256)];
    } else {
        for (u32 x = 0; x < count; ++x, u += du, v += dv) {
            float dx = u * 2 - 1, dy = v * 2 - 1;
            float t = sqrtf(dx * dx + dy * dy);
            dst[x] = over(dst[x], lut[clamp_index(t * 255, 256)]);
        }
    }
}
