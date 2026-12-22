#include "scene_painting.h"
#include <math.h>
#include <string.h>

_Static_assert(sizeof(scene_painted_panel_t) == 7, "stored in NVS");

static int16_t to_units(float m)
{
    float u = roundf(m / SCENE_PAINTING_UNIT_M);
    if (u > INT16_MAX) return INT16_MAX;
    if (u < INT16_MIN) return INT16_MIN;
    return (int16_t)u;
}

scene_painted_panel_t scene_painting_entry(float x_m, float y_m, const uint8_t rgb[3])
{
    return (scene_painted_panel_t){
        .x = to_units(x_m), .y = to_units(y_m), .r = rgb[0], .g = rgb[1], .b = rgb[2],
    };
}

void scene_painting_color_at(const scene_painted_panel_t *panels, size_t count,
                             float x_m, float y_m, uint8_t rgb[3])
{
    memset(rgb, 0, 3);
    int32_t x = to_units(x_m), y = to_units(y_m);
    int64_t best = INT64_MAX;
    for (size_t i = 0; i < count; i++) {
        int64_t dx = x - panels[i].x, dy = y - panels[i].y;
        int64_t d = dx * dx + dy * dy;
        if (d >= best) continue;
        best   = d;
        rgb[0] = panels[i].r;
        rgb[1] = panels[i].g;
        rgb[2] = panels[i].b;
        if (d == 0) return;
    }
}
