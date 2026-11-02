#include "effect_static.h"
#include "../palette.h"

static esp_err_t effect_static_update(const scene_t *scene, scene_runtime_ctx_t *ctx, uint32_t ts_ms)
{
    (void)ctx;
    (void)ts_ms;

    palette_color_t c = palette_sample(scene, 0.0f, false);
    return scene_write_all(c.r, c.g, c.b, c.w, 255);
}

static const uint8_t k_default_palette[][3] = {
    { 255, 240, 200 },
};

const scene_engine_desc_t effect_static_desc = {
    .engine_type           = "static",
    .name                  = "Static",
    .description           = "All tiles show one colour.",
    .uses_audio            = false,
    .palette_min           = 1,
    .palette_max           = 1,
    .palette_hint          = "The colour to show",
    .default_palette       = k_default_palette,
    .default_palette_count = SCENE_ARRAY_LEN(k_default_palette),
    .params                = NULL,
    .param_count           = 0,
    .update                = effect_static_update,
};
