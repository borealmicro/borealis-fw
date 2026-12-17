#pragma once

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BOARD_LED_STAT      CONFIG_BOARD_LED_STAT
#define BOARD_UART_TX       CONFIG_BOARD_UART_TX
#define BOARD_UART_RX       CONFIG_BOARD_UART_RX
#define BOARD_USER_BUTTON   CONFIG_BOARD_USER_BUTTON
#define BOARD_I2C_SCL       CONFIG_BOARD_I2C_SCL
#define BOARD_I2C_SDA       CONFIG_BOARD_I2C_SDA

#if CONFIG_BOREALIS_BOARD_A1
#define BOARD_LEAF_EDGE     CONFIG_BOARD_LEAF_EDGE
#define BOARD_I2S_WS        CONFIG_BOARD_I2S_WS
#define BOARD_I2S_CLK       CONFIG_BOARD_I2S_CLK
#define BOARD_I2S_DATA      CONFIG_BOARD_I2S_DATA
#endif

#if CONFIG_BOREALIS_BOARD_S1
#define BOARD_PDM_CLK       CONFIG_BOARD_PDM_CLK
#define BOARD_PDM_DATA      CONFIG_BOARD_PDM_DATA
#endif

// Stack size for a task that needs `bytes` on the ESP32-C3. The same code
// takes more on the ESP32-S3: its Xtensa cores spill whole register windows.
#if CONFIG_IDF_TARGET_ARCH_XTENSA
#define BOARD_STACK(bytes)  ((bytes) * 3 / 2)
#else
#define BOARD_STACK(bytes)  (bytes)
#endif

#ifdef __cplusplus
}
#endif
