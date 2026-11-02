#include "scene_runtime.h"
#include "nanoleaf_fw.h"
#include <string.h>
#include <esp_timer.h>

esp_err_t scene_runtime_reset(scene_runtime_ctx_t *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->start_time_ms = (uint32_t)(esp_timer_get_time() / 1000);

    // Copy per-tile phase offsets from the tile network so each tile has a
    // stable, unique animation seed that persists across scene changes.
    const nanoleaf_network_t *net = nanoleaf_get_network();
    for (int i = 0; i < net->count && i < NANOLEAF_MAX_TILES; i++) {
        ctx->tile_phase[i] = net->tiles[i].phase_offset;
    }

    return ESP_OK;
}
