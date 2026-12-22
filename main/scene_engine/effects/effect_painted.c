#include "effect_painted.h"
#include <nanoleaf_fw.h>
#include <string.h>

// ctx->tile_state[i][0..2] = tile i's colour (r, g, b).

// The picture doesn't move, so only tiles that differ from what they last got
// are written. Every so often all are, to repair any that missed a command.
#define REFRESH_FRAMES (10 * SCENE_ENGINE_FPS_DEFAULT)

void effect_painted_prepare(const scene_t *scene, scene_runtime_ctx_t *ctx,
                            const scene_painted_panel_t *panels, size_t count)
{
    const nanoleaf_network_t *net = nanoleaf_get_network();
    for (int i = 0; i < net->count && i < NANOLEAF_MAX_TILES; i++) {
        const nanoleaf_tile_t *t = &net->tiles[i];
        if (count == 0) {
            // The painting is missing or couldn't be read.
            memcpy(ctx->tile_state[i], scene->palette[0], 3);
        } else if (t->positioned) {
            scene_painting_color_at(panels, count, t->x, t->y, ctx->tile_state[i]);
        }
    }
}

static esp_err_t effect_painted_update(const scene_t *scene, scene_runtime_ctx_t *ctx, uint32_t ts_ms)
{
    (void)scene;
    (void)ts_ms;

    const nanoleaf_network_t *net = nanoleaf_get_network();
    bool refresh = ctx->frame_count % REFRESH_FRAMES == 0;
    esp_err_t result = ESP_OK;
    for (int i = 0; i < net->count && i < NANOLEAF_MAX_TILES; i++) {
        const uint8_t *c  = ctx->tile_state[i];
        uint16_t       id = net->tiles[i].short_id;
        esp_err_t err = refresh ? scene_write_tile(id, c[0], c[1], c[2], 255)
                                : scene_update_tile(id, c[0], c[1], c[2], 255);
        if (err != ESP_OK) result = err;
    }
    return result;
}

static const uint8_t k_default_palette[][3] = {
    { 255, 240, 200 },
};

const scene_engine_desc_t effect_painted_desc = {
    .engine_type           = "painted",
    .name                  = "Painting",
    .description           = "Each panel shows the colour it was painted.",
    .uses_audio            = false,
    .per_panel             = true,
    .palette_min           = 1,
    .palette_max           = 8,
    .palette_hint          = "The painting's main colours, for previews",
    .default_palette       = k_default_palette,
    .default_palette_count = SCENE_ARRAY_LEN(k_default_palette),
    .params                = NULL,
    .param_count           = 0,
    .update                = effect_painted_update,
};
