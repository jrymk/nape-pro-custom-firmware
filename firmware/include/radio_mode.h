#pragma once
#include <stdbool.h>
#include <stdint.h>
/* One controller owner per boot. Opposite wireless mode requires a clean
 * controller reset: the ROM provides no supported BLE host teardown. */
bool nape_radio_is_ble(void);
bool nape_radio_claim_ble(void);
bool nape_radio_claim_ppt(void);
void nape_radio_select(bool ble);
bool nape_radio_keyboard(const uint8_t report[8]);
bool nape_radio_consumer(uint8_t buttons);
void nape_ppt_idle(unsigned level);
bool nape_ppt_parked(void);
bool nape_ppt_config_recent(void);
