#pragma once

#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// I2S DMA ring: 4 x 256 frames of 32 bits (one 16 ms analysis hop each, 64 ms
// in all). The driver default (6 x 240) costs ~1.7 KB more heap for no gain.
#define AUDIO_ENGINE_HW_DMA_DESC_NUM   4
#define AUDIO_ENGINE_HW_DMA_FRAME_NUM  256
#define AUDIO_ENGINE_HW_DMA_BYTES      (AUDIO_ENGINE_HW_DMA_DESC_NUM * AUDIO_ENGINE_HW_DMA_FRAME_NUM * 4)

/**
 * @brief Bring up the I2S RX channel for the SPH0645LM4H microphone.
 *
 * Configures I2S in std/Philips mode, mono, 16 kHz, reading the left slot
 * (the mic's SEL pin is tied to GND on this board, which per the SPH0645
 * datasheet selects the left channel).
 *
 * @return ESP_OK on success.
 */
esp_err_t audio_engine_hw_init(void);

/**
 * @brief Tear down the I2S RX channel (disable + delete).
 *
 * Used to stop capturing entirely when no audio-reactive scene is active.
 */
void audio_engine_hw_deinit(void);

/**
 * @brief Block until `count` 32-bit I2S frames have been read, or timeout.
 *
 * Each element of `buf` is one raw 32-bit I2S sample word: a signed value
 * MSB-justified in the word, with the SPH0645's 18 significant bits at the
 * top (treat it as a full-scale int32). This layout was checked by ear from
 * raw captures.
 *
 * @param buf        Destination buffer, `count` elements.
 * @param count      Number of 32-bit samples to read.
 * @param timeout_ms Max time to wait for the DMA read to complete.
 * @return ESP_OK, or an error from i2s_channel_read.
 */
esp_err_t audio_engine_hw_read(int32_t *buf, size_t count, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
