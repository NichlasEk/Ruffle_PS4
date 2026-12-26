#include "media.h"
#include <ctype.h>
#include <dirent.h>
#include <emmintrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static int compare_entries(const void *l, const void *r) {
    return strcmp(((const MediaEntry *)l)->path, ((const MediaEntry *)r)->path);
}

static void append(MediaList *list, const char *path, const char *name) {
    if (list->count == MEDIA_CAPACITY) return;
    MediaEntry *entry = &list->entries[list->count++];
    memcpy(entry->path, path, strlen(path) + 1);
    size_t n = strlen(name) - 4, used = 0;
    for (size_t i = 0; i < n && used + 1 < sizeof(entry->label); i++) {
        unsigned char c = (unsigned char)name[i];
        if ((c & 0xC0) == 0x80) continue;
        if (c >= 128 || c == '_' || c == '-') c = ' ';
        if (c == ' ' && (!used || entry->label[used - 1] == ' ')) continue;
        entry->label[used++] = (char)toupper(c);
    }
    entry->label[used] = 0;
}

static void scan_dir(MediaList *games, MediaList *movies, const char *dir, bool folders) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *entry;
    while ((entry = readdir(d))) {
        const char *name = entry->d_name;
        if (*name == '.') continue;
        char path[MEDIA_PATH];
        int len = snprintf(path, sizeof(path), "%s/%s", dir, name);
        if (len < 0 || (size_t)len >= sizeof(path)) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (folders && S_ISDIR(st.st_mode)) {
            scan_dir(NULL, movies, path, false);
            continue;
        }
        size_t n = strlen(name);
        if (!S_ISREG(st.st_mode) || n <= 4) continue;
        const char *ext = name + n - 4;
        if (games && !strcasecmp(ext, ".swf")) append(games, path, name);
        if (!strcasecmp(ext, ".mp4")) append(movies, path, name);
    }
    closedir(d);
}

void media_scan(MediaList *games, MediaList *movies, const char *swf_dir, const char *video_dir) {
    games->count = movies->count = 0;
    scan_dir(games, movies, swf_dir, false);
    scan_dir(NULL, movies, video_dir, true);
    qsort(games->entries, games->count, sizeof(MediaEntry), compare_entries);
    qsort(movies->entries, movies->count, sizeof(MediaEntry), compare_entries);
}

size_t media_resample(AudioResampler *r, const int16_t *src, size_t frames, unsigned channels, unsigned rate,
                      int16_t *out, size_t capacity) {
    if (!r || !src || !out || !frames || channels < 1 || channels > 8 || rate < 8000 || rate > 192000 ||
        frames > 8192)
        return 0;
    if (rate != r->rate) *r = (AudioResampler){.rate = rate};
    uint32_t end = (uint32_t)frames * 48000;
    size_t need = r->phase >= end ? 0 : (end - r->phase + rate - 1) / rate;
    if (need > capacity) return 0;
    if (rate == 48000 && channels == 2) {
        memcpy(out, src, frames * 2 * sizeof(*src));
        return frames;
    }
    unsigned right = channels > 1;
    if (!r->primed) {
        r->prev[0] = src[0];
        r->prev[1] = src[right];
        r->primed = true;
    }
    // Linear interpolation with a one-sample delay, so no future packet is needed.
    for (size_t j = 0; j < need; j++, r->phase += rate) {
        size_t i = (r->phase / 48000) * channels;
        int32_t t = r->phase % 48000;
        const int16_t *prev = i ? src + i - channels : r->prev;
        out[j * 2] = (int16_t)((prev[0] * (48000 - t) + src[i] * t) / 48000);
        out[j * 2 + 1] = (int16_t)((prev[right] * (48000 - t) + src[i + right] * t) / 48000);
    }
    r->phase -= end;
    r->prev[0] = src[(frames - 1) * channels];
    r->prev[1] = src[(frames - 1) * channels + right];
    return need;
}

// NV12 is a luma plane followed by interleaved CbCr at half resolution.
// Coefficients use six fractional bits. Saturate before narrowing to 8 bits.
typedef struct {
    int16_t y0, y, rv, gu, gv, bu;
} YuvMatrix;

static inline uint32_t clamp8(int x) { return x <= 0 ? 0u : (x >= 255 * 64 ? 255u : (unsigned)x >> 6); }

static inline void convert_row(const uint8_t *y, const uint8_t *uv, uint32_t *dst, unsigned width,
                               YuvMatrix m) {
    const __m128i zero = _mm_setzero_si128(), alpha = _mm_set1_epi8(-1);
    const __m128i center = _mm_set1_epi16(128), round = _mm_set1_epi16(32);
    unsigned x = 0;
    for (; x + 8 <= width; x += 8) {
        __m128i luma = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(y + x)), zero);
        luma = _mm_sub_epi16(luma, _mm_set1_epi16(m.y0));
        luma = _mm_add_epi16(_mm_mullo_epi16(luma, _mm_set1_epi16(m.y)), round);
        __m128i chroma = _mm_loadl_epi64((const __m128i *)(uv + x));
        __m128i u = _mm_sub_epi16(_mm_and_si128(chroma, _mm_set1_epi16(255)), center);
        __m128i v = _mm_sub_epi16(_mm_srli_epi16(chroma, 8), center);
        u = _mm_unpacklo_epi16(u, u);
        v = _mm_unpacklo_epi16(v, v);
        __m128i red = _mm_adds_epi16(luma, _mm_mullo_epi16(v, _mm_set1_epi16(m.rv)));
        __m128i green = _mm_sub_epi16(luma, _mm_add_epi16(_mm_mullo_epi16(u, _mm_set1_epi16(m.gu)),
                                                          _mm_mullo_epi16(v, _mm_set1_epi16(m.gv))));
        __m128i blue = _mm_adds_epi16(luma, _mm_mullo_epi16(u, _mm_set1_epi16(m.bu)));
        red = _mm_packus_epi16(_mm_srai_epi16(red, 6), zero);
        green = _mm_packus_epi16(_mm_srai_epi16(green, 6), zero);
        blue = _mm_packus_epi16(_mm_srai_epi16(blue, 6), zero);
        __m128i bg = _mm_unpacklo_epi8(blue, green), ra = _mm_unpacklo_epi8(red, alpha);
        _mm_storeu_si128((__m128i *)(dst + x), _mm_unpacklo_epi16(bg, ra));
        _mm_storeu_si128((__m128i *)(dst + x + 4), _mm_unpackhi_epi16(bg, ra));
    }
    for (; x < width; x++) {
        int l = (y[x] - m.y0) * m.y + 32;
        int u = uv[x & ~1u] - 128, v = uv[x | 1u] - 128;
        dst[x] = 0xff000000u | (clamp8(l + v * m.rv) << 16) | (clamp8(l - u * m.gu - v * m.gv) << 8) |
                 clamp8(l + u * m.bu);
    }
}

static void black(uint32_t *dst, size_t count) {
    for (size_t i = 0; i < count; i++) dst[i] = 0xff000000u;
}

bool video_present_nv12(const VideoFrame *src, uint32_t *dst, unsigned width, unsigned height, bool stretch) {
    if (!src || !src->pixels || !dst || !width || !height || width > 1920 || height > 1080 ||
        src->height > 2176 || src->pitch > 4096 || src->left >= src->pitch || src->top >= src->height ||
        !src->width || !src->visible_height || src->width > src->pitch - src->left ||
        src->visible_height > src->height - src->top || ((src->left | src->pitch | src->height) & 1))
        return false;

    const unsigned w = src->width, h = src->visible_height;
    const bool hd = h >= 720;
    const YuvMatrix matrix =
        src->full_range
            ? (hd ? (YuvMatrix){0, 64, 101, 12, 30, 119} : (YuvMatrix){0, 64, 90, 22, 46, 113})
            : (hd ? (YuvMatrix){16, 75, 115, 14, 34, 135} : (YuvMatrix){16, 75, 102, 25, 52, 129});
    unsigned dw = width, dh = height;
    if (!stretch) {
        if (width * h > height * w)
            dw = (height * w + h / 2) / h;
        else
            dh = (width * h + w / 2) / w;
    }
    if (!dw || !dh) return false;
    unsigned left = (width - dw) / 2, top = (height - dh) / 2;
    const uint8_t *uv = src->pixels + (size_t)src->pitch * src->height;
    uint32_t row[4096];
    uint16_t xmap[1920];
    if (dw != w)
        for (unsigned x = 0; x < dw; x++) xmap[x] = (uint16_t)(((2 * x + 1) * w) / (2 * dw));
    black(dst, top * width);
    for (unsigned y = 0; y < dh; y++) {
        unsigned sy = src->top + ((2 * y + 1) * h) / (2 * dh);
        const uint8_t *luma = src->pixels + sy * src->pitch + src->left;
        const uint8_t *chroma = uv + (sy / 2) * src->pitch + src->left;
        uint32_t *line = dst + (top + y) * width;
        black(line, left);
        if (dw == w) {
            convert_row(luma, chroma, line + left, w, matrix);
        } else {
            convert_row(luma, chroma, row, w, matrix);
            for (unsigned x = 0; x < dw; x++) line[left + x] = row[xmap[x]];
        }
        black(line + left + dw, width - left - dw);
    }
    black(dst + (top + dh) * width, (height - top - dh) * width);
    return true;
}
