#include "shapes_bus.h"
#include "board.h"
#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_check.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <hal/uart_ll.h>
#include <freertos/FreeRTOS.h>
#include <string.h>

#if BOREALIS_MOCK_PANELS
#include "mock_panels.h"
#endif

static const char *TAG = "shapes_bus";

#define BUS_UART        UART_NUM_1
#define BUS_BAUD        1000000

// 500 panels' colours are 3 KB in one frame, and their layout string up to
// 4 KB, against 128 bytes in the UART's FIFOs. The driver's interrupt keeps
// up through these buffers, on this core and from IRAM
// (CONFIG_UART_ISR_IN_IRAM), so neither other tasks nor flash writes hold it
// up. With no TX buffer the driver would refill the FIFO from this task.
#define BUS_RX_BUFFER   4608
#define BUS_TX_BUFFER   4096
// Interrupt with half a FIFO to spare, 0.6 ms. The defaults leave 0.1 ms.
#define BUS_FIFO_MARGIN 64

// Quiet time between one exchange and the next. With 50 us or less, panels
// lose their place: they ignore colours and answer polls with a lone CC
// until the layout is read again. Two panels never did with 100 us.
#define BUS_QUIET_US    500

// How long one more byte takes to arrive and be handed over.
#define BUS_TRAILER_US  250

static int64_t s_last_activity_us;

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
#if BOREALIS_MOCK_PANELS
    QueueHandle_t events;
    ESP_RETURN_ON_ERROR(uart_driver_install(BUS_UART, BUS_RX_BUFFER, BUS_TX_BUFFER, 200, &events, ESP_INTR_FLAG_IRAM), TAG, "UART driver");
#else
    ESP_RETURN_ON_ERROR(uart_driver_install(BUS_UART, BUS_RX_BUFFER, BUS_TX_BUFFER, 0, NULL, ESP_INTR_FLAG_IRAM), TAG, "UART driver");
#endif
    ESP_RETURN_ON_ERROR(uart_param_config(BUS_UART, &config), TAG, "UART config");
    ESP_RETURN_ON_ERROR(uart_set_rx_full_threshold(BUS_UART, BUS_FIFO_MARGIN), TAG, "RX threshold");
#if BOREALIS_MOCK_PANELS
    // The UART talks to itself; real panels see an idle wire.
    ESP_RETURN_ON_ERROR(uart_set_loop_back(BUS_UART, true), TAG, "loopback");
    mock_panels_init(events);
    return ESP_OK;
#endif
    ESP_RETURN_ON_ERROR(uart_set_pin(BUS_UART, BOARD_UART_TX, BOARD_UART_RX,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE), TAG, "UART pins");
    // The receive buffer is off while we send a 0, which leaves RX undriven.
    return gpio_pullup_en((gpio_num_t)BOARD_UART_RX);
}

esp_err_t shapes_bus_send(const uint8_t *cmd, size_t len)
{
    int64_t quiet = esp_timer_get_time() - s_last_activity_us;
    if (quiet < BUS_QUIET_US) esp_rom_delay_us(BUS_QUIET_US - quiet);

#if BOREALIS_MOCK_PANELS
    int64_t start = mock_panels_before_send();
#endif
    bool sent = uart_write_bytes(BUS_UART, cmd, len) == (int)len;
    uart_set_tx_empty_threshold(BUS_UART, BUS_FIFO_MARGIN); // each write resets it
    esp_err_t err = uart_wait_tx_done(BUS_UART, pdMS_TO_TICKS(20 + len / 100) + 1); // 10 us a byte
    s_last_activity_us = esp_timer_get_time();
#if BOREALIS_MOCK_PANELS
    mock_panels_answer(BUS_UART, cmd, len, start);
#endif
    return sent ? err : ESP_FAIL;
}

// Take what the UART has handed over, without waiting.
static size_t take_buffered(uint8_t *reply, size_t n, size_t cap)
{
    size_t more = 0;
    uart_get_buffered_data_len(BUS_UART, &more);
    if (more > cap - n) more = cap - n;
    if (more == 0) return n;
    int got = uart_read_bytes(BUS_UART, &reply[n], more, 0);
    return got > 0 ? n + got : n;
}

// Read a reply; see the header for when it stops.
static size_t receive(uint8_t *reply, size_t cap, size_t enough, int end,
                      uint32_t wait_ms, uint32_t gap_ms)
{
    size_t n = 0;
    while (n < cap) {
        // Wait for one byte, then take the rest of what came with it: the
        // UART hands over a burst when the wire goes quiet.
        uint32_t ms = n == 0 ? wait_ms : gap_ms;
        if (uart_read_bytes(BUS_UART, &reply[n], 1, pdMS_TO_TICKS(ms) + 1) != 1) break;
        size_t from = n++;
        n = take_buffered(reply, n, cap);
        if (n >= enough) {
            // The UART also hands over each BUS_FIFO_MARGIN bytes, so a poll
            // reply's final CC can still be on its way (32 panels' always
            // is). With panels added there is more: let it end first.
            esp_rom_delay_us(BUS_TRAILER_US);
            size_t had = n;
            n = take_buffered(reply, n, cap);
            if (n == had && uart_ll_get_rxfifo_len(UART_LL_GET_HW(BUS_UART)) == 0) break;
            enough = SIZE_MAX;
            continue;
        }
        if (end >= 0 && memchr(&reply[from], end, n - from) != NULL) break;
    }
    if (n > 0) s_last_activity_us = esp_timer_get_time();
    return n;
}

size_t shapes_bus_request(const uint8_t *cmd, size_t len, uint8_t *reply, size_t cap,
                          size_t enough, int end, uint32_t wait_ms, uint32_t gap_ms)
{
    uart_flush_input(BUS_UART);
    if (shapes_bus_send(cmd, len) != ESP_OK) return 0;
    return receive(reply, cap, enough, end, wait_ms, gap_ms);
}
