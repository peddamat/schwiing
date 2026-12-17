#include "bench_abi.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

static const char *PLUGIN_SO = "/opt/bench/libtorture_optimized.so";

typedef struct {
    void *dl_handle;
    const bench_plugin_api_t *api;
    void *inst;
} slot_t;

static _Atomic(slot_t *) g_slots[NUM_CHAIN_SLOTS];
static float g_slot_out[NUM_CHAIN_SLOTS][MOVE_SAMPLES] __attribute__((aligned(16)));
static int g_num_workers = 0;
static _Atomic int g_next_slot = 0;
static _Atomic uint32_t g_work_seq = 0;
static _Atomic uint32_t g_work_done = 0;
static _Atomic uint32_t g_work_flags = 0;
static _Atomic int g_reload_req = 0;

static slot_t *load_slot(int id, int slow_ms) {
    void *h = dlopen(PLUGIN_SO, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "[schwung-daemon] dlopen(%s) failed: %s\n", PLUGIN_SO, dlerror());
        return NULL;
    }
    plugin_entry_fn init = (plugin_entry_fn)dlsym(h, "schwung_plugin_init");
    if (!init) {
        fprintf(stderr, "[schwung-daemon] dlsym(schwung_plugin_init) failed: %s\n", dlerror());
        dlclose(h);
        return NULL;
    }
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
            usleep(10000);
            if (old) { old->api->destroy_instance(old->inst); dlclose(old->dl_handle); free(old); }
        }
        usleep(2000);
    }
    return NULL;
}

static inline void run_claimed_slots(uint32_t flags) {
    int idx;
    while ((idx = atomic_fetch_add_explicit(&g_next_slot, 1, memory_order_relaxed)) < NUM_CHAIN_SLOTS) {
        slot_t *s = atomic_load_explicit(&g_slots[idx], memory_order_acquire);
        if (s && s->api && s->inst) {
            s->api->process_block(s->inst, g_slot_out[idx], MOVE_FRAMES, flags);
        } else {
            memset(g_slot_out[idx], 0, sizeof(g_slot_out[idx]));
        }
    }
}

static void *worker_fn(void *arg) {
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

static void run_dsp_child(shm_ipc_t *ipc) {
    enable_aarch64_ftz();
    atomic_store(&g_next_slot, 0);
    atomic_store(&g_work_seq, 0);
    atomic_store(&g_work_done, 0);
    atomic_store(&g_work_flags, 0);
    atomic_store(&g_reload_req, 0);

    for (int i = 0; i < NUM_CHAIN_SLOTS; i++) {
        atomic_store(&g_slots[i], load_slot(i, 0));
    }

    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    g_num_workers = (ncpu >= 4) ? 2 : (ncpu >= 2 ? 1 : 0);
    for (int i = 0; i < g_num_workers; i++) {
        pthread_t t;
        pthread_create(&t, NULL, worker_fn, NULL);
        pthread_detach(t);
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
        for (int i = 0; i < MOVE_SAMPLES; i++) {
            float sum = g_slot_out[0][i] + g_slot_out[1][i]
                      + g_slot_out[2][i] + g_slot_out[3][i];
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
    if (fchmod(fd, 0666) != 0) { perror("fchmod"); }
    if (ftruncate(fd, sizeof(shm_ipc_t)) != 0) { perror("ftruncate"); return 1; }
    shm_ipc_t *ipc = mmap(NULL, sizeof(shm_ipc_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ipc == MAP_FAILED) { perror("mmap"); return 1; }
    memset(ipc, 0, sizeof(*ipc));
    fprintf(stderr, "[schwung-daemon] supervisor ready on %s\n", SHM_NAME);
    fflush(stderr);

    /* Supervisor loop: transparently restarts child on plugin SIGSEGV */
    while (1) {
        pid_t pid = fork();
        if (pid == 0) {
            run_dsp_child(ipc);
            _exit(0);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        uint32_t count = atomic_fetch_add_explicit(&ipc->daemon_restarts, 1, memory_order_relaxed) + 1;
        fprintf(stderr, "[schwung-daemon] child pid=%d exited (status=0x%x), respawn #%u\n",
                (int)pid, status, count);
        fflush(stderr);
        /* Brief backoff before respawn */
        usleep(5000);
    }
}
