#pragma once
#include <stdbool.h>
#include <stdint.h>
int nape_mouse_usb_init(void);
void nape_reports_usb(bool configured);
bool nape_usb_ready(void);
bool nape_usb_mouse(uint8_t buttons, int16_t x, int16_t y, int16_t wheel,
                    int16_t pan);
bool nape_usb_keyboard(const uint8_t report[8]);
bool nape_usb_consumer(uint8_t buttons);
unsigned nape_usb_scroll_multiplier(unsigned axis);
bool nape_radio_start(const uint8_t bond[12]);
bool nape_radio_connected(void);
#ifdef CONFIG_BT_RTL87X2G
bool nape_ble_keyboard(const uint8_t report[8]);
bool nape_ble_consumer(uint8_t buttons);
void nape_ble_diagnostics(uint8_t out[8]);
void nape_ble_power_status(uint8_t out[48]);
void nape_ble_discover(void);
void nape_ble_select_slot(unsigned slot, bool pair);
void nape_ble_bond_storage(bool writable);
void nape_ble_power_poll(uint16_t latency);
#endif
#ifndef CONFIG_BT_RTL87X2G
bool nape_radio_keyboard(const uint8_t report[8]);
bool nape_radio_consumer(uint8_t buttons);
#endif
void nape_radio_stop(void);
bool nape_radio_mouse(uint8_t buttons, int16_t x, int16_t y, int8_t wheel,
                      int8_t pan);

/* Overnight mode preserves bonds but pauses the radio until hardware input. */
#ifdef CONFIG_BT_RTL87X2G
bool nape_ble_overnight(void);
bool nape_ble_set_overnight(bool sleep);
void nape_ble_overnight_status(uint8_t out[12]);
#endif
