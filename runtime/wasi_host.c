#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include "wasi_host.h"
#include "ruffle_host.h"
#ifdef __PS4__
#include <orbis/libkernel.h>
#endif

/* WASI preview1 errno values */
#define WASI_ESUCCESS 0
#define WASI_EBADF    8
#define WASI_EFAULT   21
#define WASI_EINVAL   28
#define WASI_ENOENT   44
#define WASI_ENOSYS   52

static inline uint8_t* mem_ptr(struct w2c_wasi__snapshot__preview1* wasi, u32 addr, u32 len) {
    if (!wasi || !wasi->core) return NULL;
    wasm_rt_memory_t* m = &wasi->core->w2c_memory;
    if ((uint64_t)addr + (uint64_t)len > m->size) return NULL;
    return m->data + addr;
}

static inline void write_u32(uint8_t* p, u32 v) { memcpy(p, &v, 4); }
static inline void write_u64(uint8_t* p, u64 v) { memcpy(p, &v, 8); }
static inline u32 read_u32(const uint8_t* p) { u32 v; memcpy(&v, p, 4); return v; }

u32 w2c_wasi__snapshot__preview1_clock_time_get(
    struct w2c_wasi__snapshot__preview1* wasi, u32 clock_id, u64 precision, u32 out_ptr) {
    (void)precision;
    uint8_t* p = mem_ptr(wasi, out_ptr, 8);
    if (!p) return WASI_EFAULT;
#ifdef __PS4__
    if (clock_id == 1) { // WASI CLOCK_MONOTONIC, matching the player loop
        write_u64(p, sceKernelGetProcessTime() * 1000ULL);
        return WASI_ESUCCESS;
    }
#endif
    struct timespec ts;
    clockid_t cid = (clock_id == 0) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    if (clock_gettime(cid, &ts) != 0) {
        clock_gettime(CLOCK_REALTIME, &ts);
    }
    u64 ns = (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
    write_u64(p, ns);
    return WASI_ESUCCESS;
}

u32 w2c_wasi__snapshot__preview1_environ_sizes_get(
    struct w2c_wasi__snapshot__preview1* wasi, u32 count_ptr, u32 buf_size_ptr) {
    uint8_t* c = mem_ptr(wasi, count_ptr, 4);
    uint8_t* s = mem_ptr(wasi, buf_size_ptr, 4);
    if (!c || !s) return WASI_EFAULT;
    write_u32(c, 0);
    write_u32(s, 0);
    return WASI_ESUCCESS;
}

u32 w2c_wasi__snapshot__preview1_environ_get(
    struct w2c_wasi__snapshot__preview1* wasi, u32 env_ptr, u32 env_buf_ptr) {
    (void)wasi; (void)env_ptr; (void)env_buf_ptr;
    return WASI_ESUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_close(struct w2c_wasi__snapshot__preview1* wasi, u32 fd) {
    (void)wasi; (void)fd;
    return WASI_ESUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_fdstat_get(
    struct w2c_wasi__snapshot__preview1* wasi, u32 fd, u32 buf_ptr) {
    if (fd > 2) return WASI_EBADF;
    uint8_t* p = mem_ptr(wasi, buf_ptr, 24);
    if (!p) return WASI_EFAULT;
    memset(p, 0, 24);
    p[0] = 2; /* CHARACTER_DEVICE */
    return WASI_ESUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_filestat_get(
    struct w2c_wasi__snapshot__preview1* wasi, u32 fd, u32 buf_ptr) {
    if (fd > 2) return WASI_EBADF;
    uint8_t* p = mem_ptr(wasi, buf_ptr, 64);
    if (!p) return WASI_EFAULT;
    memset(p, 0, 64);
    return WASI_ESUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_prestat_get(
    struct w2c_wasi__snapshot__preview1* wasi, u32 fd, u32 buf_ptr) {
    (void)wasi; (void)fd; (void)buf_ptr;
    return WASI_EBADF;
}

u32 w2c_wasi__snapshot__preview1_fd_prestat_dir_name(
    struct w2c_wasi__snapshot__preview1* wasi, u32 fd, u32 path_ptr, u32 path_len) {
    (void)wasi; (void)fd; (void)path_ptr; (void)path_len;
    return WASI_EBADF;
}

u32 w2c_wasi__snapshot__preview1_fd_read(
    struct w2c_wasi__snapshot__preview1* wasi, u32 fd, u32 iovs_ptr, u32 iovs_len, u32 nread_ptr) {
    (void)fd; (void)iovs_ptr; (void)iovs_len;
    uint8_t* nr = mem_ptr(wasi, nread_ptr, 4);
    if (!nr) return WASI_EFAULT;
    write_u32(nr, 0);
    return WASI_ESUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_write(
    struct w2c_wasi__snapshot__preview1* wasi, u32 fd, u32 iovs_ptr, u32 iovs_len, u32 nwritten_ptr) {
    uint8_t* nw = mem_ptr(wasi, nwritten_ptr, 4);
    if (!nw) return WASI_EFAULT;
    u32 total = 0;
    for (u32 i = 0; i < iovs_len; i++) {
        uint8_t* iov = mem_ptr(wasi, iovs_ptr + i * 8, 8);
        if (!iov) return WASI_EFAULT;
        u32 base = read_u32(iov);
        u32 len  = read_u32(iov + 4);
        uint8_t* data = mem_ptr(wasi, base, len);
        if (!data) return WASI_EFAULT;
        if ((fd == 1 || fd == 2) && len > 0) {
            char tmp[512];
            u32 n = len < sizeof(tmp) - 1 ? len : (u32)(sizeof(tmp) - 1);
            memcpy(tmp, data, n);
            tmp[n] = '\0';
            while (n > 0 && (tmp[n - 1] == '\n' || tmp[n - 1] == '\r')) tmp[--n] = '\0';
            if (n > 0) ruffle_log("[RUFFLE] %s", tmp);
        }
        total += len;
    }
    write_u32(nw, total);
    return WASI_ESUCCESS;
}

u32 w2c_wasi__snapshot__preview1_path_open(
    struct w2c_wasi__snapshot__preview1* wasi, u32 fd, u32 dirflags, u32 path_ptr, u32 path_len,
    u32 oflags, u64 fs_rights_base, u64 fs_rights_inheriting, u32 fdflags, u32 out_fd_ptr) {
    (void)wasi; (void)fd; (void)dirflags; (void)path_ptr; (void)path_len;
    (void)oflags; (void)fs_rights_base; (void)fs_rights_inheriting; (void)fdflags; (void)out_fd_ptr;
    return WASI_ENOENT;
}

u32 w2c_wasi__snapshot__preview1_poll_oneoff(
    struct w2c_wasi__snapshot__preview1* wasi, u32 in_ptr, u32 out_ptr, u32 nsubs, u32 nevents_ptr) {
    (void)in_ptr; (void)out_ptr; (void)nsubs;
    uint8_t* ne = mem_ptr(wasi, nevents_ptr, 4);
    if (!ne) return WASI_EFAULT;
    write_u32(ne, 0);
    return WASI_ESUCCESS;
}

void w2c_wasi__snapshot__preview1_proc_exit(struct w2c_wasi__snapshot__preview1* wasi, u32 code) {
    (void)wasi;
    ruffle_log("[WASI] proc_exit(%u)", code);
    exit((int)code);
}

static uint64_t g_rng_state = 0x9E3779B97F4A7C15ULL;

u32 w2c_wasi__snapshot__preview1_random_get(
    struct w2c_wasi__snapshot__preview1* wasi, u32 buf_ptr, u32 buf_len) {
    uint8_t* p = mem_ptr(wasi, buf_ptr, buf_len);
    if (!p) return WASI_EFAULT;
    if (g_rng_state == 0x9E3779B97F4A7C15ULL) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        g_rng_state ^= ((uint64_t)ts.tv_nsec << 32) ^ (uint64_t)ts.tv_sec;
    }
    for (u32 i = 0; i < buf_len; i++) {
        g_rng_state ^= g_rng_state >> 12;
        g_rng_state ^= g_rng_state << 25;
        g_rng_state ^= g_rng_state >> 27;
        p[i] = (uint8_t)((g_rng_state * 0x2545F4914F6CDD1DULL) >> 56);
    }
    return WASI_ESUCCESS;
}

u32 w2c_wasi__snapshot__preview1_sched_yield(struct w2c_wasi__snapshot__preview1* wasi) {
    (void)wasi;
    sched_yield();
    return WASI_ESUCCESS;
}
