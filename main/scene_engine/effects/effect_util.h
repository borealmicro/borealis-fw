#pragma once

// Small helpers shared by the effects.

#include "scene_engine.h"
#include <nanoleaf_fw.h>
#include <math.h>

// Fraction [0, 1) of the cycle reached after elapsed_ms at `rate` cycles per
// second. Worked out in double: as a float, seconds since activation lose
// resolution as a scene keeps running (64 ms steps after a week), which made
// long-running animations visibly step.
static inline float effect_cycle_frac(uint32_t elapsed_ms, float rate)
{
    double cycles = (double)elapsed_ms * (double)rate / 1000.0;
    return (float)(cycles - floor(cycles));
}

// Per-frame smoothing coefficient for an exponential envelope with time
// constant tau_s (0: follow instantly).
static inline float effect_env_coef(float tau_s, float frame_s)
{
    return tau_s > 0.0f ? 1.0f - expf(-frame_s / tau_s) : 1.0f;
}

// Linear congruential generator, for cheap per-tile randomness.
static inline uint32_t effect_lcg_next(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

// Centroid of the positioned tiles, or (0, 0) if none are.
static inline void effect_layout_centroid(const nanoleaf_network_t *net, float *cx, float *cy)
{
    float x = 0.0f, y = 0.0f;
    int positioned = 0;
    for (int i = 0; i < net->count; i++) {
        if (net->tiles[i].positioned) {
            x += net->tiles[i].x;
            y += net->tiles[i].y;
            positioned++;
        }
    }
    *cx = positioned > 0 ? x / positioned : 0.0f;
    *cy = positioned > 0 ? y / positioned : 0.0f;
}
