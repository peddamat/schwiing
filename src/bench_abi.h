#pragma once
#define _GNU_SOURCE
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/futex.h>

#define MOVE_FRAMES          128
#define MOVE_CHANNELS        2
#define MOVE_SAMPLES         (MOVE_FRAMES * MOVE_CHANNELS)
#define MOVE_SPI_AUDIO_OFF   256   /* 128 frames * stereo int16 = 512 bytes */
#define NUM_CHAIN_SLOTS      4
#define SHM_NAME             "/schwung_bench_ipc"
#define CTRL_FILE            "/tmp/schwung_torture_ctrl"

/* Torture workload bitmask written live to CTRL_FILE */
#define TORTURE_DENORMALS    (1u << 0)
#define TORTURE_HEAVY_DSP    (1u << 1)
#define TORTURE_RELOAD_STORM (1u << 2)
#define TORTURE_MUTEX_NOISE  (1u << 3)
#define TORTURE_CRASH_PLUGIN (1u << 4)
#define TORTURE_RECOVERY     (1u << 5)

typedef struct {
    void *(*create_instance)(int slot_id, int slow_init_ms);
    void  (*destroy_instance)(void *inst);
    void  (*process_block)(void *inst, float *restrict out_lr, int frames, uint32_t flags);
} bench_plugin_api_t;

typedef const bench_plugin_api_t *(*plugin_entry_fn)(void);

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline void enable_aarch64_ftz(void) {
#if defined(__aarch64__)
    uint64_t fpcr;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
    fpcr |= (1ULL << 24) | (1ULL << 25); /* FZ (Flush-to-Zero) + DN (Default NaN) */
    __asm__ __volatile__("msr fpcr, %0" :: "r"(fpcr));
#endif
}

/* Cross-process futex helpers (NOT _PRIVATE, required across /dev/shm) */
static inline int futex_wait_shared(_Atomic uint32_t *uaddr, uint32_t val, const struct timespec *ts) {
    return (int)syscall(SYS_futex, (long)uaddr, (long)FUTEX_WAIT, (long)val, (long)ts, (long)0, (long)0);
}

static inline int futex_wake_shared(_Atomic uint32_t *uaddr, int count) {
    return (int)syscall(SYS_futex, (long)uaddr, (long)FUTEX_WAKE, (long)count, (long)0, (long)0, (long)0);
}

/* Intra-process futex helpers (for RT parallel DSP worker pools) */
static inline int futex_wait_private(_Atomic uint32_t *uaddr, uint32_t val, const struct timespec *ts) {
    return (int)syscall(SYS_futex, (long)uaddr, (long)FUTEX_WAIT_PRIVATE, (long)val, (long)ts, (long)0, (long)0);
}

static inline int futex_wake_private(_Atomic uint32_t *uaddr, int count) {
    return (int)syscall(SYS_futex, (long)uaddr, (long)FUTEX_WAKE_PRIVATE, (long)count, (long)0, (long)0, (long)0);
}

/* Lock-free SPSC ring buffer (replaces audio-thread mutexes for TTS/state queues) */
#define SPSC_CAP 64
typedef struct {
    _Atomic uint32_t head;
    _Atomic uint32_t tail;
    uint32_t data[SPSC_CAP];
} spsc_ring_t;

static inline int spsc_push(spsc_ring_t *r, uint32_t v) {
    uint32_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t next = (h + 1) & (SPSC_CAP - 1);
    if (next == atomic_load_explicit(&r->tail, memory_order_acquire)) return 0;
    r->data[h] = v;
    atomic_store_explicit(&r->head, next, memory_order_release);
    return 1;
}

static inline int spsc_pop(spsc_ring_t *r, uint32_t *out) {
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
    if (t == atomic_load_explicit(&r->head, memory_order_acquire)) return 0;
    *out = r->data[t];
    atomic_store_explicit(&r->tail, (t + 1) & (SPSC_CAP - 1), memory_order_release);
    return 1;
}

/* Shared-memory IPC mailbox between thin SPI shim and out-of-process DSP daemon */
typedef struct {
    _Atomic uint32_t req_seq;
    _Atomic uint32_t ack_seq;
    _Atomic uint32_t flags;
    _Atomic uint32_t daemon_restarts;
    int16_t in_pcm[MOVE_SAMPLES];
    int16_t out_pcm[MOVE_SAMPLES];
} shm_ipc_t;
