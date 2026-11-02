#include "nanoleaf_hw.h"
#include "nanoleaf_protocol.h"
#include <driver/uart.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "board.h"

static const char *TAG = "nanoleaf_hw";

#define NANOLEAF_UART_NUM UART_NUM_1
#define NANOLEAF_UART_BAUD 115200
#define NANOLEAF_UART_BUF_SIZE   256


static bool uart_initialized = false;

esp_err_t nanoleaf_uart_init(void)
{
    if (uart_initialized) {
        ESP_LOGW(TAG, "UART already initialized");
        return ESP_OK;
    }

    // Configure UART parameters
    uart_config_t uart_config = {
        .baud_rate = NANOLEAF_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    // Install UART driver
    esp_err_t err = uart_driver_install(NANOLEAF_UART_NUM, NANOLEAF_UART_BUF_SIZE * 2, 0, 0, NULL, 0);
    if (err != ESP_OK) return err;

    err = uart_param_config(NANOLEAF_UART_NUM, &uart_config);
    if (err == ESP_OK) {
        err = uart_set_pin(NANOLEAF_UART_NUM, BOARD_UART_TX, BOARD_UART_RX,
                           UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    // Invert UART TX signal
    if (err == ESP_OK) err = uart_set_line_inverse(NANOLEAF_UART_NUM, UART_SIGNAL_TXD_INV);
    if (err != ESP_OK) {
        uart_driver_delete(NANOLEAF_UART_NUM);
        return err;
    }

    // Configure edge pin for tile selection, initially low (no tile selected)
    gpio_config_t edge_pin_cfg = {
        .pin_bit_mask = (1ULL << BOARD_LEAF_EDGE),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&edge_pin_cfg);
    if (err == ESP_OK) err = gpio_set_level((gpio_num_t)BOARD_LEAF_EDGE, 0);
    if (err != ESP_OK) {
        uart_driver_delete(NANOLEAF_UART_NUM);
        return err;
    }

    uart_initialized = true;
    ESP_LOGI(TAG, "UART initialized on TX=%d, RX=%d, baud=%d", 
             BOARD_UART_TX, BOARD_UART_RX, NANOLEAF_UART_BAUD);
    ESP_LOGI(TAG, "Edge pin configured on GPIO %d", BOARD_LEAF_EDGE);
    
    return ESP_OK;
}

esp_err_t nanoleaf_uart_send(const uint8_t *data, size_t len)
{
    // Not logged: if init failed, every frame would log it.
    if (!uart_initialized) return ESP_ERR_INVALID_STATE;

    int bytes_written = uart_write_bytes(NANOLEAF_UART_NUM, data, len);
    if (bytes_written < 0) {
        ESP_LOGE(TAG, "UART write failed");
        return ESP_FAIL;
    }

    if ((size_t)bytes_written != len) {
        ESP_LOGW(TAG, "UART write incomplete: wrote %d of %d bytes", bytes_written, len);
        return ESP_ERR_INVALID_SIZE;
    }

    // Wait for transmission to complete
    uart_wait_tx_done(NANOLEAF_UART_NUM, portMAX_DELAY);
    
    return ESP_OK;
}

int nanoleaf_uart_receive(uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (!uart_initialized) {
        ESP_LOGE(TAG, "UART not initialized");
        return -1;
    }

    int bytes_read = uart_read_bytes(NANOLEAF_UART_NUM, data, len, 
                                     pdMS_TO_TICKS(timeout_ms));
    
    if (bytes_read < 0) {
        ESP_LOGE(TAG, "UART read failed");
        return -1;
    }

    return bytes_read;
}

esp_err_t nanoleaf_uart_flush(void)
{
    if (!uart_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    uart_flush(NANOLEAF_UART_NUM);
    return ESP_OK;
}

esp_err_t nanoleaf_edge_pin_select(void)
{
    esp_err_t err = gpio_set_direction((gpio_num_t)BOARD_LEAF_EDGE, GPIO_MODE_OUTPUT);
    if (err != ESP_OK) return err;
    return gpio_set_level((gpio_num_t)BOARD_LEAF_EDGE, 1);
}

esp_err_t nanoleaf_edge_pin_release(void)
{
    esp_err_t err = gpio_set_direction((gpio_num_t)BOARD_LEAF_EDGE, GPIO_MODE_OUTPUT);
    if (err != ESP_OK) return err;
    return gpio_set_level((gpio_num_t)BOARD_LEAF_EDGE, 0);
}

esp_err_t nanoleaf_edge_pin_float(void)
{
    esp_err_t err = gpio_set_direction((gpio_num_t)BOARD_LEAF_EDGE, GPIO_MODE_INPUT);
    if (err != ESP_OK) return err;
    return gpio_set_pull_mode((gpio_num_t)BOARD_LEAF_EDGE, GPIO_FLOATING);
}

bool nanoleaf_edge_pin_is_driven(void)
{
    return gpio_get_level((gpio_num_t)BOARD_LEAF_EDGE) == 1;
}
