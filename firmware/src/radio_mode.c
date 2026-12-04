#include "radio_mode.h"
#include "profile_config.h"
#include "report_transport.h"
#include <wdt/inc/rtl_wdt.h>
#include <zephyr/kernel.h>
extern void chip_reset(WDTMode_TypeDef mode);
static atomic_t owner, selected;
static unsigned candidate;
static uint32_t candidate_since;
#define DECLARE(prefix)                                                        \
  bool prefix##_start(const uint8_t bond[12]);                                 \
  void prefix##_stop(void);                                                    \
  bool prefix##_connected(void);                                               \
  bool prefix##_mouse(uint8_t, int16_t, int16_t, int8_t, int8_t)
DECLARE(nape_bt);
DECLARE(nape_ppt);
bool nape_ppt_keyboard(const uint8_t report[8]);
bool nape_ppt_consumer(uint8_t buttons);
bool nape_radio_is_ble(void) { return atomic_get(&selected) == 1; }
bool nape_radio_claim_ble(void) {
  return atomic_cas(&owner, 0, 1) || atomic_get(&owner) == 1;
}
bool nape_radio_claim_ppt(void) {
  return atomic_cas(&owner, 0, 2) || atomic_get(&owner) == 2;
}
void nape_radio_select(bool ble) {
  unsigned next = ble ? 1 : 2;
  if (atomic_get(&owner) && atomic_get(&owner) != next) {
    uint32_t now = k_uptime_get_32();
    if (candidate != next) {
      candidate = next;
      candidate_since = now;
      return;
    }
    if (now - candidate_since < 200 || nape_config_transfer_active())
      return;
    nape_radio_stop();
    /* Physical selector persists across reset; profiles and bonds stay intact.
     */
    k_msleep(100);
    chip_reset(RESET_ALL);
  }
  candidate = 0;
  atomic_set(&selected, next);
}
bool nape_radio_start(const uint8_t bond[12]) {
  return nape_radio_is_ble() ? nape_bt_start(bond) : nape_ppt_start(bond);
}
void nape_radio_stop(void) {
  if (nape_radio_is_ble())
    nape_bt_stop();
  else
    nape_ppt_stop();
}
bool nape_radio_connected(void) {
  return nape_radio_is_ble() ? nape_bt_connected() : nape_ppt_connected();
}
bool nape_radio_mouse(uint8_t b, int16_t x, int16_t y, int8_t w, int8_t p) {
  return nape_radio_is_ble() ? nape_bt_mouse(b, x, y, w, p)
                             : nape_ppt_mouse(b, x, y, w, p);
}
bool nape_radio_keyboard(const uint8_t r[8]) {
  return nape_radio_is_ble() ? nape_ble_keyboard(r) : nape_ppt_keyboard(r);
}
bool nape_radio_consumer(uint8_t b) {
  return nape_radio_is_ble() ? nape_ble_consumer(b) : nape_ppt_consumer(b);
}
