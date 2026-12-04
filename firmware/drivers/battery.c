/* RTL87x2G ADC returns calibrated pin millivolts in a 32-bit sample. */
#include "board_input.h"
#include <zephyr/drivers/adc.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device_runtime.h>

/* Board SDK extension: cancel only this caller's pending asynchronous sample,
 * stop the peripheral and complete the ADC context before releasing power. */
extern void adc_rtl87x2g_cancel(const struct device *, struct k_poll_signal *);

static atomic_t pending;
bool nape_battery_busy(void) { return atomic_get(&pending); }
static atomic_t level = ATOMIC_INIT(-1);
int nape_battery_percent(void) { return atomic_get(&level); }

/* Only the maintenance thread calls this. Keep the USB command loop responsive
 * even if the converter fails to deliver a completion interrupt. */
void nape_battery_poll(void) {
  static const struct adc_channel_cfg channel = {.channel_id = 3,
                                                 .gain = ADC_GAIN_1,
                                                 .reference = ADC_REF_INTERNAL,
                                                 .acquisition_time =
                                                     ADC_ACQ_TIME_DEFAULT};
  static int32_t pin_mv;
  static const struct adc_sequence sequence = {.channels = BIT(3),
                                               .resolution = 12,
                                               .buffer = &pin_mv,
                                               .buffer_size = sizeof(pin_mv)};
  static struct k_poll_signal done;
  static bool configured;
  static int64_t next, deadline;
  int64_t now = k_uptime_get();
  const struct device *adc = DEVICE_DT_GET(DT_NODELABEL(adc));
  if (atomic_get(&pending)) {
    unsigned complete;
    int rc;
    k_poll_signal_check(&done, &complete, &rc);
    if (!complete && now >= deadline) {
      adc_rtl87x2g_cancel(adc, &done);
      k_poll_signal_check(&done, &complete, &rc);
    }
    if (complete) {
      /* Stock thresholds at the 1 MΩ / 220 kΩ divider. Reject a floating
       * or disconnected input instead of reporting a plausible percentage. */
      int percent = rc || pin_mv < 450 || pin_mv > 810
                        ? -1
                        : CLAMP(((pin_mv - 600) * 100 + 70) / 140, 0, 100);
      atomic_set(&level, percent);
      atomic_clear(&pending);
      pm_device_runtime_put(adc);
    }
    return;
  }
  if (now < next)
    return;
  next = now + 30000;
  if (!configured) {
    if (!device_is_ready(adc) || adc_channel_setup(adc, &channel))
      return;
    if (pm_device_runtime_enable(adc))
      return;
    k_poll_signal_init(&done);
    configured = true;
  }
  if (pm_device_runtime_get(adc))
    return;
  k_poll_signal_reset(&done);
  deadline = now + 100;
  atomic_set(&pending, adc_read_async(adc, &sequence, &done) == 0);
  if (!atomic_get(&pending)) {
    atomic_set(&level, -1);
    pm_device_runtime_put(adc);
  }
}
