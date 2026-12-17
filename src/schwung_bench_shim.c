#include "bench_abi.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

/* Real/next libc or emulator symbols */
static int   (*real_open)(const char *, int, ...) = NULL;
static int   (*real_open64)(const char *, int, ...) = NULL;
static int   (*real_openat)(int, const char *, int, ...) = NULL;
static void *(*real_mmap)(void *, size_t, int, int, int, off_t) = NULL;
static int   (*real_ioctl)(int, unsigned long, ...) = NULL;

static int      g_spi_fd = -1;
static uint8_t *g_hw_buf = NULL;
static uint8_t *g_shadow_buf = NULL;
static size_t   g_buf_len = 0;

/* Telemetry */
static FILE *g_csv = NULL;
static uint64_t g_cycle = 0;
static uint64_t g_last_ctrl_ns = 0;
static uint32_t g_flags = 0;
static uint32_t g_reload_counter = 0;

/* Shared slot state */
typedef struct {
    void *dl_handle;
    const bench_plugin_api_t *api;
    void *inst;
} slot_handle_t;

#if defined(BENCH_MODE_BASELINE)
static slot_handle_t *g_slots[NUM_CHAIN_SLOTS];
static pthread_mutex_t g_tts_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_tts_shared_val = 0;
static const char *PLUGIN_SO = "/opt/bench/libtorture_baseline.so";

#elif defined(BENCH_MODE_OPTIMIZED)
static _Atomic(slot_handle_t *) g_slots[NUM_CHAIN_SLOTS];
static _Atomic int g_reload_req = 0;
static spsc_ring_t g_tts_ring;
static const char *PLUGIN_SO = "/opt/bench/libtorture_optimized.so";

/* 3-worker parallel pool for Slots 1..3 (audio thread runs Slot 0) */
typedef struct {
    int slot_idx;
    float out_lr[MOVE_SAMPLES];
    _Atomic uint32_t go_seq;
    _Atomic uint32_t done_seq;
} worker_slot_t;
static worker_slot_t g_workers[NUM_CHAIN_SLOTS];

#elif defined(BENCH_MODE_ISOLATED)
static shm_ipc_t *g_ipc = NULL;
#endif

static void resolve_syms(void) {
    if (!real_open)   real_open   = dlsym(RTLD_NEXT, "open");
    if (!real_open64) real_open64 = dlsym(RTLD_NEXT, "open64");
    if (!real_openat) real_openat = dlsym(RTLD_NEXT, "openat");
    if (!real_mmap)   real_mmap   = dlsym(RTLD_NEXT, "mmap");
    if (!real_ioctl)  real_ioctl  = dlsym(RTLD_NEXT, "ioctl");
}

static uint32_t poll_ctrl_flags(uint64_t t_ns) {
    /* Poll control file every 50 ms (off hot path via cached timestamp) */
    if (t_ns - g_last_ctrl_ns < 50000000ULL) return g_flags;
    g_last_ctrl_ns = t_ns;
    int fd = real_open(CTRL_FILE, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        char buf[32] = {0};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) g_flags = (uint32_t)strtoul(buf, NULL, 0);
    }
    return g_flags;
}

#if defined(BENCH_MODE_BASELINE) || defined(BENCH_MODE_OPTIMIZED)
static slot_handle_t *load_slot_sync(int slot_id, int slow_ms) {
    void *h = dlopen(PLUGIN_SO, RTLD_NOW | RTLD_LOCAL);
    if (!h) return NULL;
    plugin_entry_fn init = (plugin_entry_fn)dlsym(h, "schwung_plugin_init");
    if (!init) { dlclose(h); return NULL; }
    const bench_plugin_api_t *api = init();
    void *inst = api->create_instance(slot_id, slow_ms);
    slot_handle_t *sh = malloc(sizeof(*sh));
    sh->dl_handle = h;
    sh->api = api;
    sh->inst = inst;
    return sh;
}

static void unload_slot_sync(slot_handle_t *sh) {
    if (!sh) return;
    if (sh->api && sh->inst) sh->api->destroy_instance(sh->inst);
    if (sh->dl_handle) dlclose(sh->dl_handle);
    free(sh);
}
#endif

/* Background thread simulating TTS / state serializer contention */
static void *noisy_bg_thread(void *arg) {
    (void)arg;
    while (1) {
        if (g_flags & TORTURE_MUTEX_NOISE) {
#if defined(BENCH_MODE_BASELINE)
            pthread_mutex_lock(&g_tts_mutex);
            /* Simulate slow TTS synthesis / JSON state serialization holding mutex */
            struct timespec ts = {0, 3500000L}; /* 3.5 ms hold */
            nanosleep(&ts, NULL);
            g_tts_shared_val++;
            pthread_mutex_unlock(&g_tts_mutex);
#elif defined(BENCH_MODE_OPTIMIZED)
            struct timespec ts = {0, 3500000L};
            nanosleep(&ts, NULL);
            spsc_push(&g_tts_ring, 1);
#endif
        } else {
            usleep(10000);
        }
    }
    return NULL;
}

#if defined(BENCH_MODE_OPTIMIZED)
/* Async background plugin loader (eliminates dlopen/create_instance from RT thread) */
static void *async_loader_thread(void *arg) {
    (void)arg;
    while (1) {
        if (atomic_exchange(&g_reload_req, 0)) {
            slot_handle_t *fresh = load_slot_sync(0, 12);
            slot_handle_t *old = atomic_exchange_explicit(&g_slots[0], fresh, memory_order_acq_rel);
            /* Brief grace period (1 audio period) before freeing retired slot */
            usleep(4000);
            unload_slot_sync(old);
        }
        usleep(2000);
    }
    return NULL;
}

/* Parallel DSP worker for Slots 1..3 */
static void *dsp_worker_fn(void *arg) {
    worker_slot_t *w = (worker_slot_t *)arg;
    enable_aarch64_ftz();
    uint32_t seen = 0;
    while (1) {
        uint32_t seq;
        while ((seq = atomic_load_explicit(&w->go_seq, memory_order_acquire)) == seen) {
            /* Short spin for sub-microsecond wakeup; falls back cleanly under contention */
            __asm__ __volatile__("yield");
        }
        seen = seq;
        slot_handle_t *sh = atomic_load_explicit(&g_slots[w->slot_idx], memory_order_acquire);
        if (sh && sh->api && sh->inst) {
            sh->api->process_block(sh->inst, w->out_lr, MOVE_FRAMES, g_flags);
        } else {
            memset(w->out_lr, 0, sizeof(w->out_lr));
        }
        atomic_store_explicit(&w->done_seq, seq, memory_order_release);
    }
    return NULL;
}
#endif

static void init_bench_engine(void) {
    static int initialized = 0;
    if (initialized) return;
    initialized = 1;

    const char *csv_path = getenv("SCHWUNG_METRICS_CSV");
    g_csv = fopen(csv_path ? csv_path : "/tmp/schwung_metrics.csv", "w");
    if (g_csv) {
        fprintf(g_csv, "cycle,flags,dt_us,xrun,daemon_restarts\n");
        fflush(g_csv);
    }

    pthread_t bg;
#if defined(BENCH_MODE_BASELINE)
    for (int i = 0; i < NUM_CHAIN_SLOTS; i++) g_slots[i] = load_slot_sync(i, 0);
    pthread_create(&bg, NULL, noisy_bg_thread, NULL);
    pthread_detach(bg);

#elif defined(BENCH_MODE_OPTIMIZED)
    enable_aarch64_ftz();
    for (int i = 0; i < NUM_CHAIN_SLOTS; i++) {
        atomic_store(&g_slots[i], load_slot_sync(i, 0));
        g_workers[i].slot_idx = i;
        atomic_store(&g_workers[i].go_seq, 0);
        atomic_store(&g_workers[i].done_seq, 0);
        if (i > 0) {
            pthread_t wt;
            pthread_create(&wt, NULL, dsp_worker_fn, &g_workers[i]);
            pthread_detach(wt);
        }
    }
    pthread_t ldr;
    pthread_create(&ldr, NULL, async_loader_thread, NULL);
    pthread_detach(ldr);
    pthread_create(&bg, NULL, noisy_bg_thread, NULL);
    pthread_detach(bg);

#elif defined(BENCH_MODE_ISOLATED)
    int fd = shm_open(SHM_NAME, O_RDWR, 0666);
    if (fd >= 0) {
        g_ipc = mmap(NULL, sizeof(shm_ipc_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
    }
#endif
}

static inline void mix_float_to_i16(int16_t *restrict dst, const float *restrict src) {
    for (int i = 0; i < MOVE_SAMPLES; i++) {
        int32_t v = (int32_t)dst[i] + (int32_t)(src[i] * 16384.0f);
        if (v > 32767) v = 32767;
        else if (v < -32768) v = -32768;
        dst[i] = (int16_t)v;
    }
}

static void run_pre_transfer_hook(void) {
    init_bench_engine();
    uint64_t t0 = now_ns();
    uint32_t flags = poll_ctrl_flags(t0);
    uint32_t restarts = 0;

    /* Copy Move's shadow TX slice (OLED + LEDs + 512B Audio OUT) to hardware buffer */
    memcpy(g_hw_buf, g_shadow_buf, 1024);
    int16_t *audio_out = (int16_t *)(g_hw_buf + MOVE_SPI_AUDIO_OFF);

#if defined(BENCH_MODE_BASELINE)
    /* Periodic synchronous reload storm on RT thread (every ~120 cycles ≈ 350 ms) */
    if ((flags & TORTURE_RELOAD_STORM) && (++g_reload_counter % 120 == 0)) {
        unload_slot_sync(g_slots[0]);
        g_slots[0] = load_slot_sync(0, 12); /* 12 ms blocking stall on RT thread! */
    }
    /* Blocking mutex lock on RT thread when TTS/state noise is active */
    if (flags & TORTURE_MUTEX_NOISE) {
        pthread_mutex_lock(&g_tts_mutex);
        (void)g_tts_shared_val;
        pthread_mutex_unlock(&g_tts_mutex);
    }
    float mix[MOVE_SAMPLES] = {0};
    float tmp[MOVE_SAMPLES];
    for (int i = 0; i < NUM_CHAIN_SLOTS; i++) {
        if (g_slots[i]) {
            g_slots[i]->api->process_block(g_slots[i]->inst, tmp, MOVE_FRAMES, flags);
            for (int s = 0; s < MOVE_SAMPLES; s++) mix[s] += tmp[s];
        }
    }
    mix_float_to_i16(audio_out, mix);

#elif defined(BENCH_MODE_OPTIMIZED)
    enable_aarch64_ftz();
    if ((flags & TORTURE_RELOAD_STORM) && (++g_reload_counter % 120 == 0)) {
        atomic_store(&g_reload_req, 1); /* Non-blocking handoff to loader thread */
    }
    uint32_t msg;
    while (spsc_pop(&g_tts_ring, &msg)) { (void)msg; }

    /* Kick Slots 1..3 on parallel worker threads while RT thread runs Slot 0 */
    uint32_t seq = (uint32_t)(g_cycle + 1);
    for (int i = 1; i < NUM_CHAIN_SLOTS; i++) {
        atomic_store_explicit(&g_workers[i].go_seq, seq, memory_order_release);
    }
    slot_handle_t *s0 = atomic_load_explicit(&g_slots[0], memory_order_acquire);
    if (s0 && s0->api && s0->inst) {
        s0->api->process_block(s0->inst, g_workers[0].out_lr, MOVE_FRAMES, flags);
    } else {
        memset(g_workers[0].out_lr, 0, sizeof(g_workers[0].out_lr));
    }
    /* Join workers */
    for (int i = 1; i < NUM_CHAIN_SLOTS; i++) {
        while (atomic_load_explicit(&g_workers[i].done_seq, memory_order_acquire) != seq) {
            __asm__ __volatile__("yield");
        }
    }
    float mix[MOVE_SAMPLES];
    for (int s = 0; s < MOVE_SAMPLES; s++) {
        mix[s] = g_workers[0].out_lr[s] + g_workers[1].out_lr[s]
               + g_workers[2].out_lr[s] + g_workers[3].out_lr[s];
    }
    mix_float_to_i16(audio_out, mix);

#elif defined(BENCH_MODE_ISOLATED)
    if (g_ipc) {
        memcpy(g_ipc->in_pcm, audio_out, MOVE_SAMPLES * sizeof(int16_t));
        atomic_store_explicit(&g_ipc->flags, flags, memory_order_relaxed);
        uint32_t seq = atomic_fetch_add_explicit(&g_ipc->req_seq, 1, memory_order_release) + 1;
        futex_wake_shared(&g_ipc->req_seq, 1);

        /* Bounded 750 us wait: a crashed/hung DSP daemon CANNOT kill or stall Move */
        struct timespec timeout = { 0, 750000L };
        uint32_t ack = atomic_load_explicit(&g_ipc->ack_seq, memory_order_acquire);
        if (ack != seq) {
            futex_wait_shared(&g_ipc->ack_seq, ack, &timeout);
            ack = atomic_load_explicit(&g_ipc->ack_seq, memory_order_acquire);
        }
        if (ack == seq) {
            for (int i = 0; i < MOVE_SAMPLES; i++) {
                int32_t v = (int32_t)audio_out[i] + (int32_t)g_ipc->out_pcm[i];
                audio_out[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
            }
        }
        restarts = atomic_load_explicit(&g_ipc->daemon_restarts, memory_order_relaxed);
    }
#endif

    uint64_t dt_us = (now_ns() - t0) / 1000ULL;
    g_cycle++;
    if (g_csv && (dt_us > 900 || (g_cycle % 10 == 0))) {
        fprintf(g_csv, "%llu,%u,%llu,%d,%u\n",
                (unsigned long long)g_cycle, flags,
                (unsigned long long)dt_us, dt_us > 900 ? 1 : 0, restarts);
        if (g_cycle % 100 == 0 || dt_us > 900) fflush(g_csv);
    }
}

/* --- Hooked libc entry points --- */
static int is_spi_path(const char *path) {
    return path && strstr(path, "ablspi") != NULL;
}

int open(const char *path, int flags, ...) {
    resolve_syms();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    int fd = (flags & O_CREAT) ? real_open(path, flags, mode) : real_open(path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int open64(const char *path, int flags, ...) {
    resolve_syms();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    int fd = (flags & O_CREAT) ? real_open64(path, flags, mode) : real_open64(path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int openat(int dirfd, const char *path, int flags, ...) {
    resolve_syms();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    int fd = (flags & O_CREAT) ? real_openat(dirfd, path, flags, mode) : real_openat(dirfd, path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    resolve_syms();
    void *p = real_mmap(addr, len, prot, flags, fd, off);
    if (fd >= 0 && fd == g_spi_fd && p != MAP_FAILED && len >= 4096) {
        g_hw_buf = (uint8_t *)p;
        g_buf_len = len;
        g_shadow_buf = calloc(1, len);
        return g_shadow_buf;
    }
    return p;
}

int ioctl(int fd, unsigned long req, ...) {
    resolve_syms();
    va_list ap; va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    if (fd >= 0 && fd == g_spi_fd && g_hw_buf && g_shadow_buf) {
        run_pre_transfer_hook();
        int rc = real_ioctl(fd, req, arg);
        /* Post-transfer: scoped RX copy (MIDI IN + status at Offset 2048..4095) */
        memcpy(g_shadow_buf + 2048, g_hw_buf + 2048, g_buf_len - 2048);
        return rc;
    }
    return real_ioctl(fd, req, arg);
}
