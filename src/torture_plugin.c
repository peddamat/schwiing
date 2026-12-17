#include "bench_abi.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NUM_VOICES 24

typedef struct {
    int slot_id;
    float phase[NUM_VOICES];
    float z1[NUM_VOICES];
    float z2[NUM_VOICES];
    uint32_t block_count;
} torture_inst_t;

static void *create_instance(int slot_id, int slow_init_ms) {
    if (slow_init_ms > 0) {
        /* Simulates real-world SoundFont/wavetable/patch init (observed up to 14.3 ms) */
        struct timespec ts = { slow_init_ms / 1000, (slow_init_ms % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }
    torture_inst_t *st = calloc(1, sizeof(*st));
    if (!st) return NULL;
    st->slot_id = slot_id;
    for (int v = 0; v < NUM_VOICES; v++) {
        st->z1[v] = 1e-34f; /* Seed near subnormal boundary */
        st->z2[v] = 1e-34f;
        st->phase[v] = (float)v * 0.13f;
    }
    return st;
}

static void destroy_instance(void *inst) {
    free(inst);
}

static void process_block(void *inst, float *restrict out_lr, int frames, uint32_t flags) {
    torture_inst_t *st = (torture_inst_t *)inst;
    st->block_count++;

    /* Test 5: Deliberate third-party plugin segfault on slot 0 */
    if ((flags & TORTURE_CRASH_PLUGIN) && st->slot_id == 0) {
        volatile int *boom = NULL;
        *boom = 0xDEAD;
    }

    memset(out_lr, 0, sizeof(float) * (size_t)(frames * 2));

    /* Test 1: Denormal storm — decaying 2-pole IIR feedback bank into subnormals */
    if (flags & TORTURE_DENORMALS) {
        for (int n = 0; n < frames; n++) {
            float acc = 0.0f;
            for (int v = 0; v < NUM_VOICES; v++) {
                float y = st->z1[v] * 0.992f - st->z2[v] * 0.001f;
                st->z2[v] = st->z1[v];
                st->z1[v] = y;
                /* Re-seed periodically so we stay continuously inside subnormal range */
                if (st->z1[v] == 0.0f) st->z1[v] = 1e-36f;
                acc += y;
            }
            out_lr[n * 2]     += acc;
            out_lr[n * 2 + 1] += acc;
        }
    }

    /* Test 2: Heavy 4-slot polyphonic saturator/oscillator bank (benefits from NEON + 4-core) */
    if (flags & TORTURE_HEAVY_DSP) {
        const float dt = 0.017f + (float)st->slot_id * 0.003f;
        for (int v = 0; v < NUM_VOICES; v++) {
            float ph = st->phase[v];
            float f1 = st->z1[v];
            for (int n = 0; n < frames; n++) {
                ph += dt * (1.0f + 0.02f * (float)v);
                if (ph > 6.2831853f) ph -= 6.2831853f;
                float s = sinf(ph) + 0.5f * cosf(ph * 2.0f);
                f1 += 0.12f * (tanhf(s * 1.5f) - f1);
                out_lr[n * 2]     += f1 * 0.01f;
                out_lr[n * 2 + 1] += f1 * 0.01f;
            }
            st->phase[v] = ph;
            st->z1[v] = f1;
        }
    }
}

static const bench_plugin_api_t API = {
    .create_instance  = create_instance,
    .destroy_instance = destroy_instance,
    .process_block    = process_block,
};

const bench_plugin_api_t *schwung_plugin_init(void) { return &API; }
