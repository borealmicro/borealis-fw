#include "palette.h"
#include <math.h>
#include <stddef.h>

// -------------------------------------------------------------------------
// RGB interpolation
// -------------------------------------------------------------------------

palette_color_t palette_lerp(palette_color_t a, palette_color_t b, float t)
{
    if (t <= 0.0f) return a;
    if (t >= 1.0f) return b;
    return (palette_color_t){
        .r = (uint8_t)(a.r + (b.r - a.r) * t),
        .g = (uint8_t)(a.g + (b.g - a.g) * t),
        .b = (uint8_t)(a.b + (b.b - a.b) * t),
        .w = (uint8_t)(a.w + (b.w - a.w) * t),
    };
}

palette_color_t palette_sample(const scene_t *scene, float t, bool wrap)
{
    if (scene->palette_count == 0)
        return (palette_color_t){0, 0, 0, 0};
    if (scene->palette_count == 1) {
        const uint8_t *p = scene->palette[0];
        return (palette_color_t){p[0], p[1], p[2], p[3]};
    }

    if (wrap) {
        t = t - floorf(t); // wrap to [0, 1)
        if (t < 0.0f) t += 1.0f;
    } else {
        if (t <= 0.0f) {
            const uint8_t *p = scene->palette[0];
            return (palette_color_t){p[0], p[1], p[2], p[3]};
        }
        if (t >= 1.0f) {
            const uint8_t *p = scene->palette[scene->palette_count - 1];
            return (palette_color_t){p[0], p[1], p[2], p[3]};
        }
    }

    float scaled = t * (float)(scene->palette_count - 1 + (wrap ? 1 : 0));
    int   lo     = (int)scaled;
    float frac   = scaled - (float)lo;

    int hi;
    if (wrap) {
        lo = lo % scene->palette_count;
        hi = (lo + 1) % scene->palette_count;
    } else {
        if (lo >= scene->palette_count - 1) {
            const uint8_t *p = scene->palette[scene->palette_count - 1];
            return (palette_color_t){p[0], p[1], p[2], p[3]};
        }
        hi = lo + 1;
    }

    palette_color_t ca = {scene->palette[lo][0], scene->palette[lo][1],
                          scene->palette[lo][2], scene->palette[lo][3]};
    palette_color_t cb = {scene->palette[hi][0], scene->palette[hi][1],
                          scene->palette[hi][2], scene->palette[hi][3]};
    return palette_lerp(ca, cb, frac);
}
