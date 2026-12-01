#include "audio_engine_hw.h"
#include "board.h"
#include <driver/i2s_std.h>
#include <esp_log.h>

static const char *TAG = "audio_engine_hw";

#define AUDIO_SAMPLE_RATE_HZ  16000

static i2s_chan_handle_t s_rx_chan = NULL;

esp_err_t audio_engine_hw_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num  = AUDIO_ENGINE_HW_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = AUDIO_ENGINE_HW_DMA_FRAME_NUM;
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
        return err;
    }

    // Philips/standard I2S format at 32 bits/slot: the SPH0645 outputs 18
    // significant bits MSB-justified, so the low bits of each 32-bit word
    // are just quantization noise/zero.
    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)BOARD_I2S_CLK,
            .ws   = (gpio_num_t)BOARD_I2S_WS,
            .dout = I2S_GPIO_UNUSED,
            .din  = (gpio_num_t)BOARD_I2S_DATA,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };

    // On C3/C6 (I2S HW v2) the default slot config sets slot_mask = BOTH even
    // in mono mode, which captures both slots and doubles the sample count.
    // The SPH0645 only drives the left slot (SEL tied to GND on this board).
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

    err = i2s_channel_init_std_mode(s_rx_chan, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_rx_chan);
        s_rx_chan = NULL;
        return err;
    }

    err = i2s_channel_enable(s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_rx_chan);
        s_rx_chan = NULL;
        return err;
    }

    ESP_LOGI(TAG, "I2S mic RX ready: WS=%d BCLK=%d DATA=%d @ %d Hz",
             BOARD_I2S_WS, BOARD_I2S_CLK, BOARD_I2S_DATA, AUDIO_SAMPLE_RATE_HZ);
    return ESP_OK;
}

void audio_engine_hw_deinit(void)
{
    if (s_rx_chan == NULL) return;
    i2s_channel_disable(s_rx_chan);
    i2s_del_channel(s_rx_chan);
    s_rx_chan = NULL;
}

esp_err_t audio_engine_hw_read(int32_t *buf, size_t count, uint32_t timeout_ms)
{
    if (s_rx_chan == NULL) return ESP_ERR_INVALID_STATE;
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_rx_chan, buf, count * sizeof(int32_t),
                                      &bytes_read, timeout_ms);
    if (err != ESP_OK) return err;
    return (bytes_read == count * sizeof(int32_t)) ? ESP_OK : ESP_ERR_TIMEOUT;
}
