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

#define SPI_CMD_TRANSFER 0x0aU

/* Real/next libc or emulator symbols */
static int   (*real_open)(const char *, int, ...) = NULL;
static int   (*real_open64)(const char *, int, ...) = NULL;
static int   (*real_openat)(int, const char *, int, ...) = NULL;
static int   (*real_openat64)(int, const char *, int, ...) = NULL;
static int   (*real___open_2)(const char *, int) = NULL;
static int   (*real___open64_2)(const char *, int) = NULL;
static int   (*real___openat_2)(int, const char *, int) = NULL;
static int   (*real___openat64_2)(int, const char *, int) = NULL;
static int   (*real_close)(int) = NULL;
static void *(*real_mmap)(void *, size_t, int, int, int, off_t) = NULL;
static int   (*real_ioctl)(int, unsigned long, ...) = NULL;
static long  (*real_syscall)(long, ...) = NULL;

static int      g_spi_fd = -1;
static uint8_t *g_hw_buf = NULL;
static uint8_t *g_shadow_buf = NULL;
static size_t   g_buf_len = 0;

/* Telemetry */
static FILE *g_csv = NULL;
static uint64_t g_cycle = 0;
static uint64_t g_last_ctrl_ns = 0;
static uint32_t g_flags = 0;
static uint32_t g_prev_flags = 0xFFFFFFFFu;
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

/* Topology-aware futex worker pool (2 workers on 4 vCPUs = 3 DSP threads on Cores 0-2) */
static float g_slot_out[NUM_CHAIN_SLOTS][MOVE_SAMPLES] __attribute__((aligned(16)));
static int g_num_workers = 0;
static _Atomic int g_next_slot = 0;
static _Atomic uint32_t g_work_seq = 0;
static _Atomic uint32_t g_work_done = 0;
static _Atomic uint32_t g_work_flags = 0;

#elif defined(BENCH_MODE_ISOLATED)
static shm_ipc_t *g_ipc = NULL;
#endif

static void resolve_syms(void) {
    if (!real_open)         real_open         = dlsym(RTLD_NEXT, "open");
    if (!real_open64)       real_open64       = dlsym(RTLD_NEXT, "open64");
    if (!real_openat)       real_openat       = dlsym(RTLD_NEXT, "openat");
    if (!real_openat64)     real_openat64     = dlsym(RTLD_NEXT, "openat64");
    if (!real___open_2)     real___open_2     = dlsym(RTLD_NEXT, "__open_2");
    if (!real___open64_2)   real___open64_2   = dlsym(RTLD_NEXT, "__open64_2");
    if (!real___openat_2)   real___openat_2   = dlsym(RTLD_NEXT, "__openat_2");
    if (!real___openat64_2) real___openat64_2 = dlsym(RTLD_NEXT, "__openat64_2");
    if (!real_close)        real_close        = dlsym(RTLD_NEXT, "close");
    if (!real_mmap)         real_mmap         = dlsym(RTLD_NEXT, "mmap");
    if (!real_ioctl)        real_ioctl        = dlsym(RTLD_NEXT, "ioctl");
    if (!real_syscall)      real_syscall      = dlsym(RTLD_NEXT, "syscall");
}

static uint32_t poll_ctrl_flags(uint64_t t_ns) {
    /* Poll control file every 50 ms (off hot path via cached timestamp) */
    if (g_last_ctrl_ns != 0 && (t_ns - g_last_ctrl_ns < 50000000ULL)) return g_flags;
    g_last_ctrl_ns = t_ns;
    int fd = real_open(CTRL_FILE, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        char buf[32] = {0};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        real_close(fd);
        if (n > 0) g_flags = (uint32_t)strtoul(buf, NULL, 0);
    }
    return g_flags;
}

#if defined(BENCH_MODE_BASELINE) || defined(BENCH_MODE_OPTIMIZED)
static slot_handle_t *load_slot_sync(int slot_id, int slow_ms) {
    void *h = dlopen(PLUGIN_SO, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "[schwung-bench] dlopen(%s) failed: %s\n", PLUGIN_SO, dlerror());
        return NULL;
    }
    plugin_entry_fn init = (plugin_entry_fn)dlsym(h, "schwung_plugin_init");
    if (!init) {
        fprintf(stderr, "[schwung-bench] dlsym(schwung_plugin_init) failed: %s\n", dlerror());
        dlclose(h);
        return NULL;
    }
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
            /* Pause outside lock so RT thread gets realistic ~3.5 ms stalls instead of 10s starvation */
            usleep(10000);
#elif defined(BENCH_MODE_OPTIMIZED)
            struct timespec ts = {0, 3500000L};
            nanosleep(&ts, NULL);
            spsc_push(&g_tts_ring, 1);
            usleep(10000);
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
            /* Grace period (>3 audio periods) before freeing retired slot */
            usleep(10000);
            unload_slot_sync(old);
        }
        usleep(2000);
    }
    return NULL;
}

static inline void run_claimed_slots(uint32_t flags) {
    int idx;
    while ((idx = atomic_fetch_add_explicit(&g_next_slot, 1, memory_order_relaxed)) < NUM_CHAIN_SLOTS) {
        slot_handle_t *sh = atomic_load_explicit(&g_slots[idx], memory_order_acquire);
        if (sh && sh->api && sh->inst) {
            sh->api->process_block(sh->inst, g_slot_out[idx], MOVE_FRAMES, flags);
        } else {
            memset(g_slot_out[idx], 0, sizeof(g_slot_out[idx]));
        }
    }
}

/* Parallel DSP worker (sleeps on private futex between blocks; steals slots atomically) */
static void *dsp_worker_fn(void *arg) {
    (void)arg;
    enable_aarch64_ftz();
    uint32_t seen = 0;
    while (1) {
        uint32_t seq;
        while ((seq = atomic_load_explicit(&g_work_seq, memory_order_acquire)) == seen) {
            futex_wait_private(&g_work_seq, seen, NULL);
        }
        seen = seq;
        uint32_t fl = atomic_load_explicit(&g_work_flags, memory_order_relaxed);
        run_claimed_slots(fl);
        if (atomic_fetch_add_explicit(&g_work_done, 1, memory_order_release) + 1 == (uint32_t)g_num_workers) {
            futex_wake_private(&g_work_done, 1);
        }
    }
    return NULL;
}
#endif

static void init_bench_engine(void) {
    static int initialized = 0;
    if (initialized) return;
    initialized = 1;

    const char *csv_path = getenv("SCHWUNG_METRICS_CSV");
    const char *target = csv_path ? csv_path : "/tmp/schwung_metrics.csv";
    g_csv = fopen(target, "w");
    if (g_csv) {
        fprintf(g_csv, "cycle,flags,dt_us,xrun,daemon_restarts\n");
        fflush(g_csv);
    } else {
        fprintf(stderr, "[schwung-bench] fopen(%s) failed: %s\n", target, strerror(errno));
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
    }
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    g_num_workers = (ncpu >= 4) ? 2 : (ncpu >= 2 ? 1 : 0);
    for (int i = 0; i < g_num_workers; i++) {
        pthread_t wt;
        pthread_create(&wt, NULL, dsp_worker_fn, NULL);
        pthread_detach(wt);
    }
    pthread_t ldr;
    pthread_create(&ldr, NULL, async_loader_thread, NULL);
    pthread_detach(ldr);
    pthread_create(&bg, NULL, noisy_bg_thread, NULL);
    pthread_detach(bg);

#elif defined(BENCH_MODE_ISOLATED)
    int fd = shm_open(SHM_NAME, O_RDWR, 0666);
    if (fd >= 0) {
        void *p = real_mmap(NULL, sizeof(shm_ipc_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        real_close(fd);
        if (p != MAP_FAILED) {
            g_ipc = (shm_ipc_t *)p;
        } else {
            fprintf(stderr, "[schwung-bench] mmap(%s) failed: %s\n", SHM_NAME, strerror(errno));
        }
    } else {
        fprintf(stderr, "[schwung-bench] shm_open(%s) failed: %s\n", SHM_NAME, strerror(errno));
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

    /* Copy Move's shadow TX slice (MIDI/OLED + 512B Audio OUT, 0x000..0x7FF) to hardware buffer */
    size_t tx_len = g_buf_len < 2048 ? g_buf_len : 2048;
    memcpy(g_hw_buf, g_shadow_buf, tx_len);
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

    /* Dispatch Slots 0..3 across RT thread + worker pool via atomic work-stealing */
    atomic_store_explicit(&g_work_flags, flags, memory_order_relaxed);
    atomic_store_explicit(&g_next_slot, 0, memory_order_relaxed);
    if (g_num_workers > 0) {
        atomic_store_explicit(&g_work_done, 0, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_work_seq, 1, memory_order_release);
        futex_wake_private(&g_work_seq, g_num_workers);
    }
    run_claimed_slots(flags);
    if (g_num_workers > 0) {
        uint32_t done;
        int spins = 0;
        while ((done = atomic_load_explicit(&g_work_done, memory_order_acquire)) < (uint32_t)g_num_workers) {
            if (++spins < 200) {
                __asm__ __volatile__("yield");
            } else {
                futex_wait_private(&g_work_done, done, NULL);
            }
        }
    }
    float mix[MOVE_SAMPLES];
    for (int s = 0; s < MOVE_SAMPLES; s++) {
        mix[s] = g_slot_out[0][s] + g_slot_out[1][s]
               + g_slot_out[2][s] + g_slot_out[3][s];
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
    int stage_changed = (flags != g_prev_flags);
    g_prev_flags = flags;
    if (g_csv && (g_cycle == 1 || stage_changed || dt_us > 900 || (g_cycle % 10 == 0))) {
        fprintf(g_csv, "%llu,%u,%llu,%d,%u\n",
                (unsigned long long)g_cycle, flags,
                (unsigned long long)dt_us, dt_us > 900 ? 1 : 0, restarts);
        if (g_cycle == 1 || stage_changed || g_cycle % 100 == 0 || dt_us > 900) fflush(g_csv);
    }
}

/* --- Hooked libc entry points --- */
static int is_spi_path(const char *path) {
    return path && strstr(path, "ablspi") != NULL;
}

static int is_spi_fd(int fd) {
    if (fd < 0) return 0;
    if (fd == g_spi_fd) return 1;
    if (g_spi_fd >= 0) return 0;
    char proc_path[64];
    char target[256];
    snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", fd);
    ssize_t len = readlink(proc_path, target, sizeof(target) - 1);
    if (len > 0) {
        target[len] = '\0';
        if (strstr(target, "ablspi") != NULL) {
            g_spi_fd = fd;
            return 1;
        }
    }
    return 0;
}

int open(const char *path, int flags, ...) {
    resolve_syms();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    int fd = (flags & O_CREAT) ? real_open(path, flags, mode) : real_open(path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int open64(const char *path, int flags, ...) {
    resolve_syms();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    int fd = (flags & O_CREAT) ? real_open64(path, flags, mode) : real_open64(path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int __open_2(const char *path, int flags) {
    resolve_syms();
    int fd = real___open_2 ? real___open_2(path, flags) : real_open(path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int __open64_2(const char *path, int flags) {
    resolve_syms();
    int fd = real___open64_2 ? real___open64_2(path, flags) : real_open64(path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int openat(int dirfd, const char *path, int flags, ...) {
    resolve_syms();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    int fd = (flags & O_CREAT) ? real_openat(dirfd, path, flags, mode) : real_openat(dirfd, path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int openat64(int dirfd, const char *path, int flags, ...) {
    resolve_syms();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    int fd = (flags & O_CREAT) ? real_openat64(dirfd, path, flags, mode) : real_openat64(dirfd, path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int __openat_2(int dirfd, const char *path, int flags) {
    resolve_syms();
    int fd = real___openat_2 ? real___openat_2(dirfd, path, flags) : real_openat(dirfd, path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int __openat64_2(int dirfd, const char *path, int flags) {
    resolve_syms();
    int fd = real___openat64_2 ? real___openat64_2(dirfd, path, flags) : real_openat64(dirfd, path, flags);
    if (fd >= 0 && is_spi_path(path)) g_spi_fd = fd;
    return fd;
}

int close(int fd) {
    resolve_syms();
    if (fd >= 0 && fd == g_spi_fd) g_spi_fd = -1;
    return real_close(fd);
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    resolve_syms();
    void *p = real_mmap(addr, len, prot, flags, fd, off);
    if (fd >= 0 && is_spi_fd(fd) && p != MAP_FAILED && len >= 4096) {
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

    if (fd >= 0 && is_spi_fd(fd) && g_hw_buf && g_shadow_buf && ((req & 0xffU) == SPI_CMD_TRANSFER)) {
        run_pre_transfer_hook();
        int rc = real_ioctl(fd, req, arg);
        /* Post-transfer: scoped RX copy (MIDI IN + status at Offset 2048..4095) */
        if (g_buf_len > 2048) {
            memcpy(g_shadow_buf + 2048, g_hw_buf + 2048, g_buf_len - 2048);
        }
        return rc;
    }
    return real_ioctl(fd, req, arg);
}

long syscall(long number, ...) {
    resolve_syms();
    va_list ap;
    va_start(ap, number);
    long a1 = va_arg(ap, long);
    long a2 = va_arg(ap, long);
    long a3 = va_arg(ap, long);
    long a4 = va_arg(ap, long);
    long a5 = va_arg(ap, long);
    long a6 = va_arg(ap, long);
    va_end(ap);

#ifdef SYS_ioctl
    if (number == SYS_ioctl) {
        int fd = (int)a1;
        unsigned long req = (unsigned long)a2;
        if (fd >= 0 && is_spi_fd(fd) && g_hw_buf && g_shadow_buf && ((req & 0xffU) == SPI_CMD_TRANSFER)) {
            run_pre_transfer_hook();
            long rc = real_syscall(number, a1, a2, a3, a4, a5, a6);
            if (g_buf_len > 2048) {
                memcpy(g_shadow_buf + 2048, g_hw_buf + 2048, g_buf_len - 2048);
            }
            return rc;
        }
    }
#endif

    long rc = real_syscall(number, a1, a2, a3, a4, a5, a6);

#ifdef SYS_openat
    if (number == SYS_openat && rc >= 0 && is_spi_path((const char *)a2)) {
        g_spi_fd = (int)rc;
    }
#endif
#ifdef SYS_open
    if (number == SYS_open && rc >= 0 && is_spi_path((const char *)a1)) {
        g_spi_fd = (int)rc;
    }
#endif

    return rc;
}
