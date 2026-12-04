/* DLPS is permitted only after controller startup and input wake arming. */
#include "board_input.h"
#include "indicator.h"
#include "nape_power.h"
#include "report_transport.h"
#include <pm.h>
#include <power_manager_unit_platform.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
extern bool rtl87x2g_pm_ready;
extern int rtl87x2g_power_init(void);
static atomic_t resting, busy = ATOMIC_INIT(1), stores, restores, refusal;
static uint32_t last_wake;
static atomic_t rtc_wakes, radio_wakes, gpio_wakes;
static POWER_CheckResult check(void) {
  uint32_t reason =
      (!atomic_get(&resting) ? 1u : 0u) | (atomic_get(&busy) ? 2u : 0u) |
      (nape_external_power() ? 4u : 0u) | (!indicator_is_dark() ? 8u : 0u) |
      (nape_battery_busy() ? 16u : 0u) | (!nape_sensor_can_sleep() ? 32u : 0u);
  atomic_set(&refusal, reason);
  return reason ? POWER_CHECK_FAIL : POWER_CHECK_PASS;
}
static void store(void) {
  nape_sensor_suspend_bus();
  atomic_inc(&stores);
}
static void restore(void) {
  /* SPI stays gated until an actual sensor transaction needs it. */
  last_wake = power_get_wakeup_reason();
  if (last_wake & 0x300)
    atomic_inc(&rtc_wakes);
  if (last_wake & 0x400)
    atomic_inc(&radio_wakes);
  if (last_wake & 0x800)
    atomic_inc(&gpio_wakes);
  atomic_inc(&restores);
}
int nape_power_init(void) {
  if (rtl87x2g_pm_ready)
    return 0;
  int rc = power_check_cb_register(check);
  if (!rc)
    rc = power_stage_cb_register(store, POWER_STAGE_STORE);
  if (!rc)
    rc = power_stage_cb_register(restore, POWER_STAGE_RESTORE);
  if (!rc)
    rc = rtl87x2g_power_init();
  if (!rc)
    rtl87x2g_pm_ready = true;
  return rc;
}
bool nape_power_resting(void) { return atomic_get(&resting); }
void nape_power_rest(bool rest) { atomic_set(&resting, rest); }
void nape_power_busy(bool value) { atomic_set(&busy, value); }
void nape_power_status(uint8_t out[48]) {
  memset(out, 0, 48);
  memcpy(out, "NPPM", 4);
  out[4] = 1;
  out[5] = rtl87x2g_pm_ready;
  out[6] = atomic_get(&resting);
  out[7] = nape_external_power();
  sys_put_le32(atomic_get(&stores), out + 8);
  sys_put_le32(atomic_get(&restores), out + 12);
  sys_put_le32(last_wake, out + 16);
  sys_put_le32(atomic_get(&refusal), out + 20);
  if (rtl87x2g_pm_ready) {
    sys_put_le32(power_get_error_code(), out + 24);
    uint32_t wakes, wake_clk, sleep_clk;
    platform_pm_get_statistics(&wakes, &wake_clk, &sleep_clk);
    sys_put_le32(wakes, out + 28);
  }
  sys_put_le32(k_uptime_get_32(), out + 32);
  sys_put_le32(atomic_get(&rtc_wakes), out + 36);
  sys_put_le32(atomic_get(&radio_wakes), out + 40);
  sys_put_le32(atomic_get(&gpio_wakes), out + 44);
}

/* Raw SDK clocks, not durations: retain them for host-side delta analysis.
 * Capture a coherent snapshot without adding another periodic task. */
void nape_power_timing_status(uint8_t out[48]) {
  memset(out, 0, 48);
  memcpy(out, "NPTM", 4);
  out[4] = 1;
#ifdef CONFIG_BT_RTL87X2G
  out[5] = nape_ble_overnight();
  nape_ble_overnight_status(out + 32);
#endif
  if (!rtl87x2g_pm_ready)
    return;
  unsigned key = irq_lock();
  uint32_t count, wake, sleep;
  platform_pm_get_statistics(&count, &wake, &sleep);
  sys_put_le32(count, out + 8);
  sys_put_le32(wake, out + 12);
  sys_put_le32(sleep, out + 16);
  sys_put_le32(platform_pm_system.total_wakeup_time, out + 20);
  sys_put_le32(platform_pm_system.total_sleep_time, out + 24);
  sys_put_le32(k_uptime_get_32(), out + 28);
  irq_unlock(key);
}
