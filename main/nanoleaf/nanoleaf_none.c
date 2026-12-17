// Stand-in panel layer for borealis-S1, until the Nanoleaf Shapes bus is
// written: the same interface as nanoleaf_fw.c, with no panels ever found.
// Everything above it (scenes, DDP, the HTTP API, setup) runs as on a
// controller with nothing plugged in.

#include "nanoleaf_fw.h"
#include "board.h"
#include <driver/gpio.h>
#include <esp_log.h>

static const char *TAG = "nanoleaf_none";

static const nanoleaf_network_t s_network = {0};

esp_err_t nanoleaf_init(void)
{
    // Hold the bus TX line at its idle level. The transmit buffer then lets
    // go of the bus, so attached panels aren't disturbed.
    gpio_set_level((gpio_num_t)BOARD_UART_TX, 1);
    const gpio_config_t tx = {
        .pin_bit_mask = 1ULL << BOARD_UART_TX,
        .mode         = GPIO_MODE_OUTPUT,
    };
    esp_err_t err = gpio_config(&tx);
    if (err != ESP_OK) return err;

    ESP_LOGW(TAG, "This build doesn't drive panels");
    return ESP_OK;
}

esp_err_t nanoleaf_discover_tiles(void)   { return ESP_ERR_NOT_FOUND; }
esp_err_t nanoleaf_compute_positions(void) { return ESP_ERR_NOT_FOUND; }
bool      nanoleaf_is_discovering(void)   { return false; }
uint32_t  nanoleaf_get_generation(void)   { return 0; }

const nanoleaf_network_t *nanoleaf_get_network(void) { return &s_network; }

bool nanoleaf_tile_lock(void)   { return true; }
void nanoleaf_tile_unlock(void) { }

esp_err_t nanoleaf_set_all(uint8_t r, uint8_t g, uint8_t b, uint8_t w, uint8_t brightness)
{
    return ESP_OK; // all zero of them
}

esp_err_t nanoleaf_set_tile(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    return ESP_ERR_NOT_FOUND;
}

esp_err_t nanoleaf_update_tile(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    return ESP_ERR_NOT_FOUND;
}
