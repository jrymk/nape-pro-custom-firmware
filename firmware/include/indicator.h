#pragma once
#include "service.h"

void indicator_set(enum state state);
void indicator_rgb(const uint8_t rgb[3], bool blink);
void indicator_recovery(void);
#ifdef CONFIG_BT_RTL87X2G
void indicator_ble_slot(unsigned slot, bool pairing);
void indicator_ble_pairing_end(void);
#endif
void indicator_calibrate(uint8_t gamma, const uint8_t gains[3],
                         uint8_t brightness);
void indicator_color(enum state state, uint32_t elapsed_ms, uint8_t rgb[3]);

bool indicator_is_dark(void);

#ifdef NAPE_LED_TEST
uint32_t indicator_test_period(void);
void indicator_test_set(uint8_t mask, uint32_t ticks);
void indicator_test_status(uint8_t out[48]);
void nape_led_test_loop(void);
#endif

void indicator_dim_config(uint16_t permille);
void indicator_dim(bool dim);

void indicator_output_status(uint8_t out[48]);

/* Input-thread power feedback; sleeping suppresses battery warnings. */
void indicator_battery(int percent, bool powered, bool charging, bool awake,
                       bool foreground);
