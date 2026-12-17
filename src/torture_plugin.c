#include "bench_abi.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NUM_VOICES 64

typedef struct {
    int slot_id;
    float phase[NUM_VOICES]     __attribute__((aligned(16)));
    float phase_inc[NUM_VOICES] __attribute__((aligned(16)));
    float z1[NUM_VOICES]        __attribute__((aligned(16)));
    float z2[NUM_VOICES]        __attribute__((aligned(16)));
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
        st->phase[v] = -1.0f + (2.0f * (float)v) / (float)NUM_VOICES;
        st->phase_inc[v] = 1.0f + 0.02f * (float)v;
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
        float *restrict z1 = st->z1;
        float *restrict z2 = st->z2;
        for (int n = 0; n < frames; n++) {
            float acc = 0.0f;
            for (int v = 0; v < NUM_VOICES; v++) {
                float y = z1[v] * 0.992f - z2[v] * 0.001f;
                z2[v] = z1[v];
                /* Re-seed periodically so we stay continuously inside subnormal range */
                z1[v] = (y == 0.0f) ? 1e-36f : y;
                acc += y;
            }
            out_lr[n * 2]     += acc;
            out_lr[n * 2 + 1] += acc;
        }
    }

    /* Test 2: Heavy 4-slot polyphonic oscillator + Padé saturator + 2-pole filter.
     * Pure-ALU SoA voice loop lets GCC (-mcpu=cortex-a72 -O3 -ffast-math -flto)
     * auto-vectorize with 128-bit AArch64 NEON alongside multi-core slot scaling. */
    if (flags & TORTURE_HEAVY_DSP) {
        const float base_dt = 0.0055f + (float)st->slot_id * 0.0011f;
        float *restrict ph = st->phase;
        const float *restrict inc = st->phase_inc;
        float *restrict z1 = st->z1;
        float *restrict z2 = st->z2;

        for (int n = 0; n < frames; n++) {
            float acc_l = 0.0f;
            float acc_r = 0.0f;
            for (int v = 0; v < NUM_VOICES; v++) {
                float p = ph[v] + base_dt * inc[v];
                p -= (p >= 1.0f) ? 2.0f : 0.0f;
                ph[v] = p;

                /* Parabolic sine + 2nd harmonic */
                float abs_p = (p < 0.0f) ? -p : p;
                float s1 = p * (4.0f - 4.0f * abs_p);

                float p2 = p * 2.0f;
                p2 -= (p2 >= 1.0f) ? 2.0f : 0.0f;
                p2 += (p2 < -1.0f) ? 2.0f : 0.0f;
                float abs_p2 = (p2 < 0.0f) ? -p2 : p2;
                float s2 = p2 * (4.0f - 4.0f * abs_p2);

                /* Padé [3/2] tanh soft-clipper: x*(27 + x^2) / (27 + 9*x^2) */
                float x = (s1 + 0.5f * s2) * 1.4f;
                float x2 = x * x;
                float sat = (x * (27.0f + x2)) / (27.0f + 9.0f * x2);

                /* 2-pole resonant low-pass filter */
                float f1 = z1[v] + 0.18f * (sat - z1[v] - 0.35f * z2[v]);
                float f2 = z2[v] + 0.18f * (f1 - z2[v]);
                z1[v] = f1;
                z2[v] = f2;

                acc_l += f1;
                acc_r += f2;
            }
            out_lr[n * 2]     += acc_l * 0.005f;
            out_lr[n * 2 + 1] += acc_r * 0.005f;
        }
    }
}

static const bench_plugin_api_t API = {
    .create_instance  = create_instance,
    .destroy_instance = destroy_instance,
    .process_block    = process_block,
};

const bench_plugin_api_t *schwung_plugin_init(void) { return &API; }
