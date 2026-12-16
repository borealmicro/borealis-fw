#include "nanoleaf_protocol.h"
#include "nanoleaf_hw.h"
#include <esp_log.h>
#include <string.h>

static const char *TAG = "nanoleaf_protocol";

// CRC16/XModem: polynomial 0x1021, init 0x0000, no reflection
uint16_t nanoleaf_calculate_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0x0000;
    
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int j = 0; j < 8; j++) {
            if (crc & 0x8000) {
                crc = (crc << 1) ^ 0x1021;
            } else {
                crc <<= 1;
            }
        }
    }
    
    return crc;
}

static esp_err_t send_command_and_wait_response(const uint8_t *cmd, size_t cmd_len, 
                                                 uint8_t *response, size_t response_len,
                                                 bool expect_response)
{
    // Flush RX buffer before sending
    nanoleaf_uart_flush();
    
    // Send command
    esp_err_t err = nanoleaf_uart_send(cmd, cmd_len);
    if (err != ESP_OK) {
        return err;
    }

    if (!expect_response || response == NULL) {
        // Half-duplex: TX is looped back to RX; drop the echo
        nanoleaf_uart_flush();
        return ESP_OK;
    }

    // Read the echo and the reply together. Flushing the echo instead races
    // the reply, which starts within 90 µs: if this task resumed any later,
    // the flush threw the reply away and the tile looked absent.
    uint8_t rx[64];
    size_t total = cmd_len + response_len;
    if (total > sizeof(rx)) return ESP_ERR_INVALID_SIZE;
    int bytes_received = nanoleaf_uart_receive(rx, total, NANOLEAF_RESPONSE_TIMEOUT_MS);
    if (bytes_received < 0) {
        return ESP_FAIL;
    }
    if ((size_t)bytes_received <= cmd_len) {
        return ESP_ERR_TIMEOUT; // no tile answered (e.g. an empty edge during discovery)
    }
    if (memcmp(rx, cmd, cmd_len) != 0) {
        ESP_LOGD(TAG, "Echo didn't match the command");
        return ESP_ERR_INVALID_RESPONSE;
    }
    size_t got = bytes_received - cmd_len;
    if (got < response_len) {
        ESP_LOGD(TAG, "Incomplete response: received %d of %d bytes", (int)got, (int)response_len);
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(response, rx + cmd_len, response_len);

    return ESP_OK;
}

esp_err_t nanoleaf_cmd_assign_short_id(const uint8_t *long_id, uint8_t short_id)
{
    uint8_t cmd[13];
    cmd[0] = NANOLEAF_CMD_ASSIGN_SHORT_ID;
    cmd[1] = NANOLEAF_SHORT_ID_ALL;  // Always 0xFF for this command
    memcpy(&cmd[2], long_id, 8);
    cmd[10] = short_id;
    
    // Calculate CRC16 of bytes 0-10
    uint16_t crc = nanoleaf_calculate_crc16(cmd, 11);
    cmd[11] = (crc >> 8) & 0xFF;  // MSB
    cmd[12] = crc & 0xFF;         // LSB
    
    uint8_t response[3];
    esp_err_t err = send_command_and_wait_response(cmd, sizeof(cmd), response, sizeof(response), true);
    if (err != ESP_OK) {
        return err;
    }
    
    // Check response: should be 0x80 0x00 0x00
    if (response[0] != NANOLEAF_RESP_ACK || response[1] != 0x00 || response[2] != 0x00) {
        ESP_LOGW(TAG, "Unexpected response to assign short ID: %02X %02X %02X", 
                 response[0], response[1], response[2]);
        return ESP_ERR_INVALID_RESPONSE;
    }
    
    return ESP_OK;
}

esp_err_t nanoleaf_cmd_set_edge_pin(uint8_t short_id, uint8_t edge_pin_mask)
{
    uint8_t cmd[3];
    cmd[0] = NANOLEAF_CMD_SET_EDGE_PIN;
    cmd[1] = short_id;
    cmd[2] = edge_pin_mask;
    
    // Every tile acks a broadcast at once, so don't wait for it
    if (short_id == NANOLEAF_SHORT_ID_ALL) {
        return send_command_and_wait_response(cmd, sizeof(cmd), NULL, 0, false);
    }

    uint8_t response[3];
    esp_err_t err = send_command_and_wait_response(cmd, sizeof(cmd), response, sizeof(response), true);
    if (err != ESP_OK) {
        return err;
    }
    
    // Check response: should be 0x80 0x00 0x00
    if (response[0] != NANOLEAF_RESP_ACK || response[1] != 0x00 || response[2] != 0x00) {
        ESP_LOGW(TAG, "Unexpected response to set edge pin: %02X %02X %02X", 
                 response[0], response[1], response[2]);
        return ESP_ERR_INVALID_RESPONSE;
    }
    
    return ESP_OK;
}

esp_err_t nanoleaf_cmd_read_long_id(uint8_t *long_id_out)
{
    uint8_t cmd[2];
    cmd[0] = NANOLEAF_CMD_READ_LONG_ID;
    cmd[1] = NANOLEAF_SHORT_ID_ALL;  // Always 0xFF for this command
    
    uint8_t response[13];
    esp_err_t err = send_command_and_wait_response(cmd, sizeof(cmd), response, sizeof(response), true);
    if (err != ESP_OK) {
        return err;
    }
    
    // Check response code: should be 0x83
    if (response[0] != NANOLEAF_RESP_READ_LONG_ID) {
        ESP_LOGW(TAG, "Unexpected response code: 0x%02X", response[0]);
        return ESP_ERR_INVALID_RESPONSE;
    }
    
    // Verify CRC16 of bytes 0-10
    uint16_t received_crc = ((uint16_t)response[11] << 8) | response[12];
    uint16_t calculated_crc = nanoleaf_calculate_crc16(response, 11);
    if (received_crc != calculated_crc) {
        ESP_LOGE(TAG, "CRC mismatch: received 0x%04X, calculated 0x%04X", received_crc, calculated_crc);
        return ESP_ERR_INVALID_CRC;
    }
    
    // Extract long ID (bytes 3-10)
    memcpy(long_id_out, &response[3], 8);
    
    return ESP_OK;
}

esp_err_t nanoleaf_cmd_fade_color(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t w, uint16_t fade_time_ms)
{
    uint8_t cmd[8];
    cmd[0] = NANOLEAF_CMD_FADE_COLOR;
    cmd[1] = short_id;
    cmd[2] = r;
    cmd[3] = g;
    cmd[4] = b;
    cmd[5] = w;
    cmd[6] = (fade_time_ms >> 8) & 0xFF;  // MSB
    cmd[7] = fade_time_ms & 0xFF;         // LSB
    
    // No response expected for this command
    return send_command_and_wait_response(cmd, sizeof(cmd), NULL, 0, false);
}

esp_err_t nanoleaf_cmd_call_unconfigured(bool *has_response)
{
    uint8_t cmd[2];
    cmd[0] = NANOLEAF_CMD_CALL_UNCONFIGURED;
    cmd[1] = NANOLEAF_SHORT_ID_ALL;
    
    uint8_t response[3];
    esp_err_t err = send_command_and_wait_response(cmd, sizeof(cmd), response, sizeof(response), true);
    
    if (err == ESP_ERR_TIMEOUT) {
        *has_response = false;
        return ESP_OK;  // No unconfigured tiles is OK
    }
    
    if (err != ESP_OK) {
        *has_response = false;
        return err;
    }
    
    // Check if response is 0x80 0x00 0x00
    if (response[0] == NANOLEAF_RESP_ACK && response[1] == 0x00 && response[2] == 0x00) {
        *has_response = true;
        return ESP_OK;
    }
    
    *has_response = false;
    ESP_LOGW(TAG, "Unexpected response to call unconfigured: %02X %02X %02X", 
             response[0], response[1], response[2]);
    return ESP_OK;  // Not a critical error
}

esp_err_t nanoleaf_cmd_check_presence(uint8_t short_id, bool *is_present)
{
    uint8_t cmd[2];
    cmd[0] = NANOLEAF_CMD_CHECK_PRESENCE;
    cmd[1] = short_id;
    
    uint8_t response[3];
    esp_err_t err = send_command_and_wait_response(cmd, sizeof(cmd), response, sizeof(response), true);
    
    if (err == ESP_ERR_TIMEOUT) {
        *is_present = false;
        return ESP_OK;
    }
    
    if (err != ESP_OK) {
        *is_present = false;
        return err;
    }
    
    // Check response: should be 0x80 0x00 0x00 if present
    if (response[0] == NANOLEAF_RESP_ACK && response[1] == 0x00 && response[2] == 0x00) {
        *is_present = true;
    } else {
        *is_present = false;
    }
    
    return ESP_OK;
}

esp_err_t nanoleaf_cmd_set_brightness(uint8_t short_id, uint8_t brightness)
{
    uint8_t cmd[3];
    cmd[0] = NANOLEAF_CMD_SET_BRIGHTNESS;
    cmd[1] = short_id;
    cmd[2] = brightness;
    
    // No response expected for this command
    return send_command_and_wait_response(cmd, sizeof(cmd), NULL, 0, false);
}

esp_err_t nanoleaf_cmd_read_info(uint8_t short_id, uint8_t *info_out)
{
    uint8_t cmd[2];
    cmd[0] = NANOLEAF_CMD_READ_INFO;
    cmd[1] = short_id;
    
    uint8_t response[22];
    esp_err_t err = send_command_and_wait_response(cmd, sizeof(cmd), response, sizeof(response), true);
    if (err != ESP_OK) {
        return err;
    }
    
    // Check response code: should be 0x8C
    if (response[0] != NANOLEAF_RESP_READ_INFO) {
        ESP_LOGW(TAG, "Unexpected response code: 0x%02X", response[0]);
        return ESP_ERR_INVALID_RESPONSE;
    }
    
    // Verify CRC16 of bytes 0-19
    uint16_t received_crc = ((uint16_t)response[20] << 8) | response[21];
    uint16_t calculated_crc = nanoleaf_calculate_crc16(response, 20);
    if (received_crc != calculated_crc) {
        ESP_LOGE(TAG, "CRC mismatch: received 0x%04X, calculated 0x%04X", received_crc, calculated_crc);
        return ESP_ERR_INVALID_CRC;
    }
    
    // Extract version info (bytes 2-20, indices 1-19 = 19 bytes)
    memcpy(info_out, &response[1], 19);
    
    return ESP_OK;
}

