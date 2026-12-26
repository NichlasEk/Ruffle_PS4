#define _POSIX_C_SOURCE 200809L
#include "media.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void check_audio(void) {
    AudioResampler state = {0};
    int16_t input[2048], out[2400];
    for (int i = 0; i < 2048; i++) input[i] = (int16_t)(i * 13);
    assert(media_resample(&state, input, 1024, 2, 48000, out, 1024) == 1024);
    assert(!memcmp(input, out, sizeof(input)));
    assert(media_resample(&state, input, 1024, 2, 44100, out, 1024) == 0);
    uint64_t count = 0;
    for (int i = 0; i < 1024; i++) {
        input[2 * i] = -32768;
        input[2 * i + 1] = 32767;
    }
    for (unsigned packet = 0; packet < 441; packet++) {
        size_t n = media_resample(&state, input, 1024, 2, 44100, out, 1200);
        assert(n == 1114 || n == 1115);
        for (size_t j = 0; j < n; j++) assert(out[j * 2] == -32768 && out[j * 2 + 1] == 32767);
        count += n;
    }
    assert(count == 480 * 1024 && state.phase == 0);

    // Splitting a ramp into packets must not introduce discontinuities.
    int16_t all[2400], split[2400];
    AudioResampler one = {0}, two = {0};
    for (int i = 0; i < 1024; i++) input[i] = (int16_t)(30 * i - 15000);
    size_t n = media_resample(&one, input, 1024, 1, 44100, all, 1200);
    size_t a = media_resample(&two, input, 513, 1, 44100, split, 1200);
    size_t b = media_resample(&two, input + 513, 511, 1, 44100, split + 2 * a, 1200 - a);
    assert(n == a + b && !memcmp(all, split, n * 4));
    for (size_t i = 0; i < n; i++) assert(all[i * 2] == all[i * 2 + 1]);
    assert(!media_resample(&state, input, 1, 0, 48000, out, 1));
    assert(!media_resample(&state, input, 1, 2, 0, out, 1));
}

static unsigned clamp(int x) { return x <= 0 ? 0u : (x >= 255 * 64 ? 255u : (unsigned)x / 64); }

static uint32_t reference(int y, int cb, int cr, bool hd, bool full) {
    int l = (full ? 64 * y : 75 * (y - 16)) + 32, u = cb - 128, v = cr - 128;
    int r = l + v * (full ? (hd ? 101 : 90) : (hd ? 115 : 102));
    int g = l - u * (full ? (hd ? 12 : 22) : (hd ? 14 : 25)) - v * (full ? (hd ? 30 : 46) : (hd ? 34 : 52));
    int b = l + u * (full ? (hd ? 119 : 113) : (hd ? 135 : 129));
    return 0xff000000u | (clamp(r) << 16) | (clamp(g) << 8) | clamp(b);
}

static void check_frame(unsigned w, unsigned h, unsigned pitch, unsigned padded, unsigned dw, unsigned dh,
                        bool wide, bool full) {
    size_t size = (size_t)pitch * padded * 3 / 2;
    uint8_t *planes = malloc(size);
    uint32_t *dst = malloc(dw * dh * sizeof(*dst));
    assert(planes && dst);
    for (size_t i = 0; i < size; i++) planes[i] = (uint8_t)(i * 157 + i / 13);
    VideoFrame frame = {planes, pitch, padded, 0, 0, w, h, full};
    assert(video_present_nv12(&frame, dst, dw, dh, wide));
    unsigned rw = dw, rh = dh;
    if (!wide && dw * h > dh * w) rw = (dh * w + h / 2) / h;
    if (!wide && dw * h < dh * w) rh = (dw * h + w / 2) / w;
    for (unsigned y = 0; y < dh; y++) {
        for (unsigned x = 0; x < dw; x++) {
            unsigned u = x - (dw - rw) / 2, v = y - (dh - rh) / 2;
            uint32_t expected = 0xff000000u;
            if (u < rw && v < rh) {
                unsigned sx = (unsigned)(((double)u + 0.5) * w / rw);
                unsigned sy = (unsigned)(((double)v + 0.5) * h / rh);
                size_t uv = pitch * (padded + sy / 2) + (sx & ~1u);
                expected = reference(planes[pitch * sy + sx], planes[uv], planes[uv + 1], h >= 720, full);
            }
            assert(dst[y * dw + x] == expected);
        }
    }
    frame.width = pitch + 1;
    assert(!video_present_nv12(&frame, dst, dw, dh, wide));
    frame.width = w;
    frame.top = UINT32_MAX;
    assert(!video_present_nv12(&frame, dst, dw, dh, wide));
    free(planes);
    free(dst);
}

static void check_scan(void) {
    char dir[] = "/tmp/ruffle-media-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    assert(!mkdir("flash", 0700) && !mkdir("videos", 0700) && !mkdir("videos/Films", 0700));
    const char *names[] = {"flash/game.Swf",        "flash/test.MP4",         "videos/Films/02 - B.mp4",
                           "videos/Films/01_A.Mp4", "videos/Films/.temp.mp4", "videos/note.txt",
                           "videos/demo.mp4",       "videos/ignored.swf"};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        FILE *f = fopen(names[i], "wb");
        assert(f && !fclose(f));
    }
    static MediaList games, movies;
    media_scan(&games, &movies, "flash", "videos");
    assert(games.count == 1 && movies.count == 4);
    assert(!strcmp(games.entries[0].label, "GAME"));
    assert(!strcmp(movies.entries[1].label, "01 A"));
    assert(!strcmp(movies.entries[2].path, "videos/Films/02 - B.mp4"));
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) assert(!unlink(names[i]));
    media_scan(&games, &movies, "flash", "videos");
    assert(!games.count && !movies.count);
    assert(!rmdir("videos/Films") && !rmdir("videos") && !rmdir("flash"));
    assert(!chdir("/") && !rmdir(dir));
}

int main(void) {
    check_audio();
    check_frame(1484, 1080, 1536, 1088, 1920, 1080, false, false);
    check_frame(1620, 1080, 1664, 1088, 1920, 1080, true, true);
    check_frame(1920, 1080, 1920, 1088, 960, 540, false, false);
    check_frame(46, 22, 48, 32, 64, 56, false, true);
    check_frame(19, 12, 20, 12, 19, 12, false, false);
    check_scan();
    puts("Media scan, NV12 conversion and audio resampling OK");
    return 0;
}
