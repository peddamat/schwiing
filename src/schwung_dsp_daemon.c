#include "bench_abi.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>

static const char *PLUGIN_SO = "/opt/bench/libtorture_optimized.so";

typedef struct {
    void *dl_handle;
    const bench_plugin_api_t *api;
    void *inst;
} slot_t;

typedef struct {
    int idx;
    float out_lr[MOVE_SAMPLES];
    _Atomic uint32_t go_seq;
    _Atomic uint32_t done_seq;
    uint32_t flags;
} d_worker_t;

static _Atomic(slot_t *) g_slots[NUM_CHAIN_SLOTS];
static d_worker_t g_workers[NUM_CHAIN_SLOTS];
static _Atomic int g_reload_req = 0;

static slot_t *load_slot(int id, int slow_ms) {
    void *h = dlopen(PLUGIN_SO, RTLD_NOW | RTLD_LOCAL);
    if (!h) return NULL;
    plugin_entry_fn init = (plugin_entry_fn)dlsym(h, "schwung_plugin_init");
    slot_t *s = malloc(sizeof(*s));
    s->dl_handle = h;
    s->api = init();
    s->inst = s->api->create_instance(id, slow_ms);
    return s;
}

static void *loader_fn(void *arg) {
    (void)arg;
    while (1) {
        if (atomic_exchange(&g_reload_req, 0)) {
            slot_t *fresh = load_slot(0, 12);
            slot_t *old = atomic_exchange_explicit(&g_slots[0], fresh, memory_order_acq_rel);
            usleep(4000);
            if (old) { old->api->destroy_instance(old->inst); dlclose(old->dl_handle); free(old); }
        }
        usleep(2000);
    }
    return NULL;
}

static void *worker_fn(void *arg) {
    d_worker_t *w = (d_worker_t *)arg;
    enable_aarch64_ftz();
    uint32_t seen = 0;
    while (1) {
        uint32_t seq;
        while ((seq = atomic_load_explicit(&w->go_seq, memory_order_acquire)) == seen) {
            __asm__ __volatile__("yield");
        }
        seen = seq;
        slot_t *s = atomic_load_explicit(&g_slots[w->idx], memory_order_acquire);
        if (s && s->api && s->inst) s->api->process_block(s->inst, w->out_lr, MOVE_FRAMES, w->flags);
        else memset(w->out_lr, 0, sizeof(w->out_lr));
        atomic_store_explicit(&w->done_seq, seq, memory_order_release);
    }
    return NULL;
}

static void run_dsp_child(shm_ipc_t *ipc) {
    enable_aarch64_ftz();
    for (int i = 0; i < NUM_CHAIN_SLOTS; i++) {
        atomic_store(&g_slots[i], load_slot(i, 0));
        g_workers[i].idx = i;
        if (i > 0) {
            pthread_t t;
            pthread_create(&t, NULL, worker_fn, &g_workers[i]);
            pthread_detach(t);
        }
    }
    pthread_t lt;
    pthread_create(&lt, NULL, loader_fn, NULL);
    pthread_detach(lt);

    uint32_t last_seq = atomic_load_explicit(&ipc->req_seq, memory_order_acquire);
    uint32_t reload_tick = 0;

    while (1) {
        uint32_t seq = atomic_load_explicit(&ipc->req_seq, memory_order_acquire);
        if (seq == last_seq) {
            futex_wait_shared(&ipc->req_seq, last_seq, NULL);
            continue;
        }
        last_seq = seq;
        uint32_t flags = atomic_load_explicit(&ipc->flags, memory_order_relaxed);
        if ((flags & TORTURE_RELOAD_STORM) && (++reload_tick % 120 == 0)) {
            atomic_store(&g_reload_req, 1);
        }

        for (int i = 1; i < NUM_CHAIN_SLOTS; i++) {
            g_workers[i].flags = flags;
            atomic_store_explicit(&g_workers[i].go_seq, seq, memory_order_release);
        }
        slot_t *s0 = atomic_load_explicit(&g_slots[0], memory_order_acquire);
        if (s0) s0->api->process_block(s0->inst, g_workers[0].out_lr, MOVE_FRAMES, flags);

        for (int i = 1; i < NUM_CHAIN_SLOTS; i++) {
            while (atomic_load_explicit(&g_workers[i].done_seq, memory_order_acquire) != seq) {
                __asm__ __volatile__("yield");
            }
        }
        for (int i = 0; i < MOVE_SAMPLES; i++) {
            float sum = g_workers[0].out_lr[i] + g_workers[1].out_lr[i]
                      + g_workers[2].out_lr[i] + g_workers[3].out_lr[i];
            int32_t v = (int32_t)(sum * 16384.0f);
            ipc->out_pcm[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
        }
        atomic_store_explicit(&ipc->ack_seq, seq, memory_order_release);
        futex_wake_shared(&ipc->ack_seq, 1);
    }
}

int main(void) {
    shm_unlink(SHM_NAME);
    int fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (fd < 0) { perror("shm_open"); return 1; }
    if (ftruncate(fd, sizeof(shm_ipc_t)) != 0) { perror("ftruncate"); return 1; }
    shm_ipc_t *ipc = mmap(NULL, sizeof(shm_ipc_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    memset(ipc, 0, sizeof(*ipc));

    /* Supervisor loop: transparently restarts child on plugin SIGSEGV */
    while (1) {
        pid_t pid = fork();
        if (pid == 0) {
            run_dsp_child(ipc);
            _exit(0);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        atomic_fetch_add_explicit(&ipc->daemon_restarts, 1, memory_order_relaxed);
        /* Brief backoff before respawn */
        usleep(5000);
    }
}
