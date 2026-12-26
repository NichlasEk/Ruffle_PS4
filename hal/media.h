#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { MEDIA_PATH = 768, MEDIA_LABEL = 160, MEDIA_CAPACITY = 128 };

typedef struct {
    char path[MEDIA_PATH];
    char label[MEDIA_LABEL];
} MediaEntry;

typedef struct {
    size_t count;
    MediaEntry entries[MEDIA_CAPACITY];
} MediaList;

// Look for games at the root and movies at the root or one folder below it.
void media_scan(MediaList *games, MediaList *movies, const char *swf_dir, const char *video_dir);

typedef struct {
    const uint8_t *pixels;
    uint32_t pitch, height;
    uint32_t left, top, width, visible_height;
    bool full_range;
} VideoFrame;

bool video_present_nv12(const VideoFrame *src, uint32_t *dst, unsigned width, unsigned height, bool stretch);

// One decoded PCM packet at a time. The fractional phase carries across packets.
typedef struct {
    uint32_t rate, phase;
    int16_t prev[2];
    bool primed;
} AudioResampler;

size_t media_resample(AudioResampler *r, const int16_t *src, size_t frames, unsigned channels, unsigned rate,
                      int16_t *out, size_t capacity);
