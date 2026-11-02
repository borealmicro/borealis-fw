#include "udp.h"
#include "borealis_ctrl.h"
#include "protocol.h"
#include "handlers.h"
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <string.h>

static const char *TAG = "borealis_udp";

#define RX_BUF_LEN  512
#define TX_BUF_LEN  512
#define TASK_STACK   4096
#define TASK_PRIORITY 5

static void udp_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket() failed: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in bind_addr = {
        .sin_family      = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port        = htons(BOREALIS_CTRL_UDP_PORT),
    };

    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "bind() failed: errno %d", errno);
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Listening on UDP port %d", BOREALIS_CTRL_UDP_PORT);

    uint8_t rx[RX_BUF_LEN];
    uint8_t tx[TX_BUF_LEN];

    while (true) {
        struct sockaddr_in sender = {0};
        socklen_t sender_len = sizeof(sender);

        int rx_len = recvfrom(sock, rx, sizeof(rx), 0,
                              (struct sockaddr *)&sender, &sender_len);
        if (rx_len <= 0) {
            ESP_LOGW(TAG, "recvfrom error: errno %d", errno);
            continue;
        }

        // Parse request
        CborParser parser;
        borealis_request_t req = {0};
        CborError parse_err = borealis_cbor_parse_request(rx, (size_t)rx_len, &parser, &req);
        if (parse_err != CborNoError) {
            ESP_LOGW(TAG, "Malformed packet (len=%d), dropped", rx_len);
            continue;
        }

        // Dispatch and encode response
        CborEncoder root_enc, result_enc;
        size_t tx_len = 0;

        CborError enc_err = borealis_cbor_begin_success(tx, sizeof(tx), req.id,
                                                        &root_enc, &result_enc);
        if (enc_err != CborNoError) {
            ESP_LOGE(TAG, "Response encoding setup failed: %d", enc_err);
            continue;
        }

        CborError handler_err = borealis_handlers_dispatch(&req, &result_enc);

        if (handler_err != CborNoError) {
            // Handler failed — send an error response instead
            const char *msg = (handler_err == CborErrorUnknownType)
                              ? "method_failed"
                              : "unknown_method";
            CborError ferr = borealis_cbor_error_response(tx, sizeof(tx), req.id, msg, &tx_len);
            if (ferr != CborNoError) {
                ESP_LOGE(TAG, "Error response encoding failed: %d", ferr);
                continue;
            }
        } else {
            enc_err = borealis_cbor_end_response(&root_enc, &result_enc, tx, &tx_len);
            if (enc_err != CborNoError) {
                ESP_LOGE(TAG, "Response finalisation failed: %d", enc_err);
                continue;
            }
        }

        sendto(sock, tx, tx_len, 0, (struct sockaddr *)&sender, sender_len);
    }
}

esp_err_t borealis_udp_start(void)
{
    BaseType_t ret = xTaskCreate(udp_task, "borealis_udp", TASK_STACK, NULL, TASK_PRIORITY, NULL);
    return (ret == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
