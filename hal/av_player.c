#include "av_player.h"
#include "ruffle_host.h"
#include <limits.h>
#include <malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <orbis/libkernel.h>
#include <orbis/Sysmodule.h>

// OpenOrbis ships the AvPlayer import library with untyped declarations.
// Keep the ABI used here private to this translation unit.
typedef void *AvHandle;
typedef void *(*AvAlloc)(void *, uint32_t, uint32_t);
typedef void (*AvFree)(void *, void *);
typedef struct {
    void *memory;
    AvAlloc alloc;
    AvFree release;
    AvAlloc alloc_texture;
    AvFree release_texture;
    void *file;
    int (*open)(void *, const char *);
    int (*close)(void *);
    int (*read_at)(void *, uint8_t *, uint64_t, uint32_t);
    uint64_t (*size)(void *);
    void *event;
    void (*callback)(void *, int, int, void *);
    uint32_t debug, priority;
    int32_t buffers;
    bool autoplay;
    uint8_t reserved[3];
    const char *language;
} AvConfig;

typedef struct {
    const int16_t *samples;
    uint64_t reserved;
    uint64_t timestamp;
    uint16_t channels, padding;
    uint32_t rate, bytes;
    char language[4];
} AvAudio;

typedef struct {
    const uint8_t *pixels;
    uint64_t reserved;
    uint64_t timestamp;
    uint32_t width, height;
    float aspect;
    char language[4];
    uint32_t fps, left, right, top, bottom, pitch;
    uint8_t luma_bits, chroma_bits, full_range, padding[37];
} AvVideo;

_Static_assert(sizeof(AvConfig) == 120 && offsetof(AvConfig, autoplay) == 108, "AvPlayerInitData");
_Static_assert(sizeof(AvAudio) == 40 && offsetof(AvAudio, channels) == 24, "AvPlayerFrameInfo");
_Static_assert(sizeof(AvVideo) == 104 && offsetof(AvVideo, pitch) == 60, "AvPlayerFrameInfoEx");

extern AvHandle sceAvPlayerInit(AvConfig *);
extern int sceAvPlayerClose(AvHandle);
extern int sceAvPlayerAddSource(AvHandle, const char *);
extern int sceAvPlayerStop(AvHandle);
extern int sceAvPlayerPause(AvHandle);
extern int sceAvPlayerResume(AvHandle);
extern bool sceAvPlayerIsActive(AvHandle);
extern bool sceAvPlayerGetVideoDataEx(AvHandle, AvVideo *);
extern bool sceAvPlayerGetAudioData(AvHandle, AvAudio *);

typedef struct {
    int fd;
    uint64_t size;
    _Atomic uint64_t bytes;
} MovieFile;

static MovieFile file = {.fd = -1};
static AvHandle player;
static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool paused;
    AudioResampler resampler;
    int16_t pcm[8192 * 2];
    size_t read, pending;
    uint32_t packets, underruns;
} audio;

static void *allocate(void *ctx, uint32_t alignment, uint32_t size) {
    (void)ctx;
    if (alignment < 16) alignment = 16;
    return memalign(alignment, size);
}

static void release(void *ctx, void *memory) {
    (void)ctx;
    free(memory);
}

// Decoder surfaces need GPU-visible memory. Use cached pages for the CPU
// reader and keep allocation data ahead of the decoder's aligned payload.
typedef struct {
    void *base;
    off_t offset;
    size_t length;
} Surface;

static void *allocate_texture(void *ctx, uint32_t alignment, uint32_t size) {
    (void)ctx;
    if (alignment < 0x4000) alignment = 0x4000;
    if ((alignment & (alignment - 1)) || alignment > 0x200000 || !size) return NULL;
    size_t length = ((size_t)size + alignment + 0x3fff) & ~(size_t)0x3fff;
    off_t offset;
    if (sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), length, alignment,
                                      ORBIS_KERNEL_WB_ONION, &offset) < 0)
        return NULL;
    void *base = NULL;
    if (sceKernelMapDirectMemory(&base, length, 0x33, 0, offset, alignment) < 0) {
        sceKernelReleaseDirectMemory(offset, length);
        return NULL;
    }
    uint8_t *pixels = (uint8_t *)base + alignment;
    Surface *header = (Surface *)pixels - 1;
    *header = (Surface){base, offset, length};
    return pixels;
}

static void release_texture(void *ctx, void *memory) {
    (void)ctx;
    if (!memory) return;
    Surface surface = *((Surface *)memory - 1);
    sceKernelMunmap(surface.base, surface.length);
    sceKernelReleaseDirectMemory(surface.offset, surface.length);
}

// A session is bound to the selected local file. AvPlayer can seek to the
// MP4 index at either end without staging the intervening media in RAM.
static int file_open(void *ctx, const char *path) {
    (void)path;
    return ((MovieFile *)ctx)->fd < 0 ? -1 : 0;
}

static int file_close(void *ctx) {
    (void)ctx;
    return 0; // Owned by movie_close(), after decoder shutdown.
}

static uint64_t file_size(void *ctx) { return ((MovieFile *)ctx)->size; }

static int read_at(void *ctx, uint8_t *dest, uint64_t offset, uint32_t size) {
    MovieFile *source = ctx;
    if (offset >= source->size) return 0;
    if (size > INT_MAX || !dest) return -1;
    if (size > source->size - offset) size = (uint32_t)(source->size - offset);
    uint32_t done = 0;
    while (done < size) {
        uint32_t part = size - done;
        if (part > 128 * 1024) part = 128 * 1024;
        size_t got = sceKernelPread(source->fd, dest + done, part, (off_t)(offset + done));
        if (got > part) return -1;
        if (!got) break;
        done += (uint32_t)got;
    }
    atomic_fetch_add_explicit(&source->bytes, done, memory_order_relaxed);
    return (int)done;
}

bool movie_open(const char *path) {
    if (player) return false;
    if (sceSysmoduleIsLoaded(ORBIS_SYSMODULE_AV_PLAYER) != 0) {
        int result = sceSysmoduleLoadModule(ORBIS_SYSMODULE_AV_PLAYER);
        if (result < 0) {
            ruffle_log("[MP4] AvPlayer module error 0x%08x", result);
            return false;
        }
    }
    file.fd = sceKernelOpen(path, 0, 0);
    if (file.fd < 0) return false;
    off_t end = sceKernelLseek(file.fd, 0, SEEK_END);
    if (end <= 0) {
        movie_close();
        return false;
    }
    file.size = (uint64_t)end;
    atomic_store(&file.bytes, 0);
    AvConfig config = {.alloc = allocate,
                       .release = release,
                       .alloc_texture = allocate_texture,
                       .release_texture = release_texture,
                       .file = &file,
                       .open = file_open,
                       .close = file_close,
                       .read_at = read_at,
                       .size = file_size,
                       .priority = 0xA0,
                       .buffers = 4,
                       .autoplay = true,
                       .language = "eng"};
    AvHandle session = sceAvPlayerInit(&config);
    int rc = session ? sceAvPlayerAddSource(session, path) : -1;
    if (rc < 0) {
        ruffle_log("[MP4] Cannot open source (0x%08x)", rc);
        if (session) sceAvPlayerClose(session);
        movie_close();
        return false;
    }
    pthread_mutex_lock(&audio_lock);
    memset(&audio, 0, sizeof(audio));
    player = session;
    pthread_mutex_unlock(&audio_lock);
    ruffle_log("[MP4] Streaming %llu bytes, 4 video buffers", (unsigned long long)file.size);
    return true;
}

void movie_close(void) {
    pthread_mutex_lock(&audio_lock);
    AvHandle session = player;
    player = NULL;
    pthread_mutex_unlock(&audio_lock);
    if (session) {
        sceAvPlayerStop(session);
        sceAvPlayerClose(session);
        ruffle_log("[MP4] Closed, read=%llu bytes, audio packets=%u underruns=%u",
                   (unsigned long long)atomic_load(&file.bytes), audio.packets, audio.underruns);
    }
    if (file.fd >= 0) sceKernelClose(file.fd);
    file.fd = -1;
}

bool movie_active(void) { return player && sceAvPlayerIsActive(player); }

bool movie_pause(bool paused) {
    pthread_mutex_lock(&audio_lock);
    int rc = paused ? sceAvPlayerPause(player) : sceAvPlayerResume(player);
    if (rc >= 0) audio.paused = paused;
    pthread_mutex_unlock(&audio_lock);
    ruffle_log("[MP4] %s rc=0x%08x", paused ? "Pause" : "Resume", rc);
    return rc >= 0;
}

int movie_frame(VideoFrame *frame, uint64_t *timestamp) {
    AvVideo v = {0};
    if (!sceAvPlayerGetVideoDataEx(player, &v)) return 0;
    // Some decoders count the stride padding in the right crop. Others
    // report a visible width and a separate, larger pitch.
    unsigned pitch = v.pitch ? v.pitch : v.width;
    if (!v.pixels || v.width > pitch || pitch > 4096 || v.height > 2176 || v.right >= pitch ||
        v.bottom >= v.height || v.top >= v.height - v.bottom || v.luma_bits > 8 || v.chroma_bits > 8)
        return -1;
    unsigned base = v.right >= pitch - v.width ? pitch : v.width;
    if (v.right >= base || v.left >= base - v.right) return -1;
    unsigned right = base - v.right;
    *frame = (VideoFrame){
        v.pixels,         pitch, v.height, v.left, v.top, right - v.left, v.height - v.top - v.bottom,
        v.full_range != 0};
    *timestamp = v.timestamp;
    return 1;
}

// Pull at AudioOut's clock. In particular, never drain all decoded audio
// at once as AvPlayer uses consumption of these packets for video sync.
bool movie_audio(int16_t *out, unsigned frames) {
    pthread_mutex_lock(&audio_lock);
    if (!player) {
        pthread_mutex_unlock(&audio_lock);
        return false;
    }
    unsigned filled = 0;
    while (!audio.paused && filled < frames) {
        if (!audio.pending) {
            AvAudio a = {0};
            if (!sceAvPlayerGetAudioData(player, &a)) {
                if (audio.packets) audio.underruns++;
                break;
            }
            if (!a.samples || !a.channels || a.channels > 8 || a.bytes % (2 * a.channels)) break;
            audio.pending = media_resample(&audio.resampler, a.samples, a.bytes / (2 * a.channels),
                                           a.channels, a.rate, audio.pcm, 8192);
            if (!audio.pending) break;
            audio.read = 0;
            if (!audio.packets++) ruffle_log("[MP4] Audio %u Hz %u ch -> 48000 stereo", a.rate, a.channels);
        }
        size_t take = frames - filled;
        if (take > audio.pending) take = audio.pending;
        memcpy(out + 2 * filled, audio.pcm + 2 * audio.read, take * 4);
        audio.pending -= take;
        audio.read += take;
        filled += (unsigned)take;
    }
    if (filled < frames) memset(out + 2 * filled, 0, (frames - filled) * 4);
    pthread_mutex_unlock(&audio_lock);
    return true;
}
