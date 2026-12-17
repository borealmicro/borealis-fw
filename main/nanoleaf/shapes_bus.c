#include "shapes_bus.h"
#include "board.h"
#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_check.h>
#include <freertos/FreeRTOS.h>
#include <string.h>

static const char *TAG = "shapes_bus";

#define BUS_UART        UART_NUM_1
#define BUS_BAUD        1000000
#define BUS_RX_BUFFER   1024

esp_err_t shapes_bus_init(void)
{
    // TX high releases the wire; hold it there before the UART takes the pin.
    gpio_set_level((gpio_num_t)BOARD_UART_TX, 1);
    ESP_RETURN_ON_ERROR(gpio_set_direction((gpio_num_t)BOARD_UART_TX, GPIO_MODE_OUTPUT), TAG, "TX pin");

    const uart_config_t config = {
        .baud_rate  = BUS_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_driver_install(BUS_UART, BUS_RX_BUFFER, 0, 0, NULL, 0), TAG, "UART driver");
    ESP_RETURN_ON_ERROR(uart_param_config(BUS_UART, &config), TAG, "UART config");
    ESP_RETURN_ON_ERROR(uart_set_pin(BUS_UART, BOARD_UART_TX, BOARD_UART_RX,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE), TAG, "UART pins");
    // The receive buffer is off while we send a 0, which leaves RX undriven.
    return gpio_pullup_en((gpio_num_t)BOARD_UART_RX);
}

esp_err_t shapes_bus_send(const uint8_t *cmd, size_t len)
{
    if (uart_write_bytes(BUS_UART, cmd, len) != (int)len) return ESP_FAIL;
    return uart_wait_tx_done(BUS_UART, pdMS_TO_TICKS(20) + 1);
}

size_t shapes_bus_request(const uint8_t *cmd, size_t len, uint8_t *reply, size_t cap,
                          size_t enough, int end, uint32_t wait_ms, uint32_t gap_ms)
{
    uart_flush_input(BUS_UART);
    if (shapes_bus_send(cmd, len) != ESP_OK) return 0;

    size_t n = 0;
    while (n < cap) {
        // Wait for one byte, then take the rest of what came with it: the
        // UART hands over a burst when the wire goes quiet.
        uint32_t ms = n == 0 ? wait_ms : gap_ms;
        if (uart_read_bytes(BUS_UART, &reply[n], 1, pdMS_TO_TICKS(ms) + 1) != 1) break;
        size_t from = n++;
        size_t more = 0;
        uart_get_buffered_data_len(BUS_UART, &more);
        if (more > cap - n) more = cap - n;
        if (more > 0) {
            int got = uart_read_bytes(BUS_UART, &reply[n], more, 0);
            if (got > 0) n += got;
        }
        if (n >= enough) break;
        if (end >= 0 && memchr(&reply[from], end, n - from) != NULL) break;
    }
    return n;
}

bool shapes_bus_crc_ok(const uint8_t *data, size_t len)
{
    if (len < 3) return false;
    uint16_t crc = 0;
    for (size_t i = 0; i < len - 2; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) crc = crc & 1 ? (crc >> 1) ^ 0xA001 : crc >> 1;
    }
    return data[len - 2] == (crc & 0xFF) && data[len - 1] == (crc >> 8);
}
