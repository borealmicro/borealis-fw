// PDM microphone (borealis-S1: Knowles SPK0641HT4H-1). The ESP32-S3's I2S0
// converts PDM to 16-bit PCM in hardware.

#include "audio_engine_hw.h"
#include "board.h"
#include <driver/i2s_pdm.h>
#include <esp_log.h>
#include <string.h>

static const char *TAG = "audio_engine_hw";

#define AUDIO_SAMPLE_RATE_HZ  16000

static i2s_chan_handle_t s_rx_chan = NULL;

esp_err_t audio_engine_hw_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num  = AUDIO_ENGINE_HW_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = AUDIO_ENGINE_HW_DMA_FRAME_NUM;
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
        return err;
    }

    // The default slot is the left one, which a mic with SELECT low drives.
    i2s_pdm_rx_config_t pdm_cfg = {
        .clk_cfg  = I2S_PDM_RX_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = (gpio_num_t)BOARD_PDM_CLK,
            .din = (gpio_num_t)BOARD_PDM_DATA,
        },
    };
    // Down-sampling by 128 clocks the mic at 2.048 MHz. The default 64 gives
    // 1.024 MHz, barely above the 1 MHz its performance mode needs.
    pdm_cfg.clk_cfg.dn_sample_mode = I2S_PDM_DSR_16S;

    err = i2s_channel_init_pdm_rx_mode(s_rx_chan, &pdm_cfg);
    if (err == ESP_OK) err = i2s_channel_enable(s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PDM mic setup failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_rx_chan);
        s_rx_chan = NULL;
        return err;
    }

    ESP_LOGI(TAG, "PDM mic RX ready: CLK=%d DATA=%d @ %d Hz",
             BOARD_PDM_CLK, BOARD_PDM_DATA, AUDIO_SAMPLE_RATE_HZ);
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

    // Read the 16-bit samples into the buffer's upper half, then widen them
    // in place from the start: a write never reaches a sample not yet read.
    uint8_t *pcm = (uint8_t *)buf + count * sizeof(int16_t);
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_rx_chan, pcm, count * sizeof(int16_t),
                                     &bytes_read, timeout_ms);
    if (err != ESP_OK) return err;
    if (bytes_read != count * sizeof(int16_t)) return ESP_ERR_TIMEOUT;
    for (size_t i = 0; i < count; i++) {
        int16_t sample;
        memcpy(&sample, pcm + i * sizeof(sample), sizeof(sample));
        buf[i] = (int32_t)sample * 65536; // full scale in 32 bits, as from the I2S mic
    }
    return ESP_OK;
}
