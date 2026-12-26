#pragma once
#include "media.h"

// The main thread owns the single AvPlayer session. Only movie_audio() is
// called on the AudioOut thread. The decoded image is valid until the next
// successful movie_frame() or movie_close().
bool movie_open(const char *path);
void movie_close(void);
bool movie_active(void);
bool movie_pause(bool paused);
int movie_frame(VideoFrame *frame, uint64_t *timestamp);
bool movie_audio(int16_t *out, unsigned frames);
