#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device_runtime.h>
#if defined(CONFIG_UART_CONSOLE)
#include <zephyr/sys/printk.h>
#endif
#include "battery_feedback.h"
#include "indicator.h"
#include "led_gamma_table.h"
#include <string.h>
#include <zephyr/sys/byteorder.h>

static const struct pwm_dt_spec led[] = {
    PWM_DT_SPEC_GET(DT_NODELABEL(red_led)),
    PWM_DT_SPEC_GET(DT_NODELABEL(green_led)),
    PWM_DT_SPEC_GET(DT_NODELABEL(blue_led)),
};
static atomic_t requested_state = ATOMIC_INIT(CONFLICT);
/* Stay dark until the loaded profile supplies its color. */
static atomic_t custom_color = ATOMIC_INIT(0);
static atomic_t recovery;
static atomic_t dark;
bool indicator_is_dark(void) { return atomic_get(&dark); }
static atomic_t calibration_gamma = ATOMIC_INIT(22);
static atomic_t calibration_scale = ATOMIC_INIT(0x64646450);
static atomic_t dim_level = ATOMIC_INIT(160), dimmed;
static void draw(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(animation, draw);
void indicator_dim_config(uint16_t permille) {
  if (atomic_set(&dim_level, MIN(permille, 1000)) != permille)
    k_work_reschedule(&animation, K_NO_WAIT);
}
void indicator_dim(bool dim) {
  if (atomic_set(&dimmed, dim) != dim)
    k_work_reschedule(&animation, K_NO_WAIT);
}
/* Updated only by the input thread; draw reads atomic animation state. */
static struct battery_feedback battery_feedback;
static atomic_t charging, charge_started, warning, warning_started, foreground;
void indicator_battery(int percent, bool powered, bool charge, bool awake,
                       bool feedback) {
  uint32_t now = k_uptime_get_32();
  if (atomic_set(&foreground, feedback) != feedback)
    k_work_reschedule(&animation, K_NO_WAIT);
  bool active = powered && charge;
  if (active != !!atomic_get(&charging)) {
    atomic_set(&charge_started, now);
    atomic_set(&charging, active);
    k_work_reschedule(&animation, K_NO_WAIT);
  }
  if ((!awake || powered || percent < 0 || percent >= 20) &&
      atomic_clear(&warning))
    k_work_reschedule(&animation, K_NO_WAIT);
  if (battery_feedback_warning(&battery_feedback, percent, powered,
                               awake && !feedback, now)) {
    atomic_set(&warning_started, now);
    atomic_set(&warning, 1);
    k_work_reschedule(&animation, K_NO_WAIT);
  }
}
#ifdef CONFIG_BT_RTL87X2G
static atomic_t ble_pattern, ble_started;
void indicator_ble_slot(unsigned slot, bool pairing) {
  atomic_set(&ble_started, k_uptime_get_32());
  atomic_set(&ble_pattern, pairing ? 4 : slot);
  k_work_reschedule(&animation, K_NO_WAIT);
}
void indicator_ble_pairing_end(void) {
  if (atomic_cas(&ble_pattern, 4, 0))
    k_work_reschedule(&animation, K_NO_WAIT);
}
#endif
void indicator_calibrate(uint8_t gamma, const uint8_t gains[3],
                         uint8_t brightness) {
  atomic_set(&calibration_scale,
             gamma ? ((uint32_t)gains[0] << 24) | ((uint32_t)gains[1] << 16) |
                         ((uint32_t)gains[2] << 8) | brightness
                   : 0x64646450);
  atomic_set(&calibration_gamma, gamma ? gamma : 22);
  k_work_reschedule(&animation, K_NO_WAIT);
}
static const struct gpio_dt_spec led_power =
    GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), led_power_gpios);
static bool power_ready;
static bool pwm_active[3];
static struct k_spinlock output_lock;
static uint8_t output_status[48];
void indicator_output_status(uint8_t out[48]) {
  k_spinlock_key_t key = k_spin_lock(&output_lock);
  memcpy(out, output_status, 48);
  k_spin_unlock(&output_lock, key);
}

#ifdef NAPE_LED_TEST
static atomic_t test_enabled, test_mask = ATOMIC_INIT(1), test_ticks;
static struct k_spinlock test_lock;
static uint32_t test_period[3], test_applied[3], test_hz[3];
static int test_error[3];
uint32_t indicator_test_period(void) {
  uint64_t hz;
  if (pwm_get_cycles_per_sec(led[0].dev, led[0].channel, &hz))
    return 0;
  return (hz * led[0].period) / 1000000000ull;
}
void indicator_test_set(uint8_t mask, uint32_t ticks) {
  atomic_set(&test_mask, mask & 7);
  atomic_set(&test_ticks, ticks);
  atomic_set(&test_enabled, 1);
  k_work_reschedule(&animation, K_NO_WAIT);
}
void indicator_test_status(uint8_t out[48]) {
  memset(out, 0, 48);
  memcpy(out, "NPLD", 4);
  out[4] = 1;
  out[5] = atomic_get(&test_mask);
  sys_put_le16(atomic_get(&test_ticks), out + 6);
  k_spinlock_key_t key = k_spin_lock(&test_lock);
  for (unsigned i = 0; i < 3; ++i) {
    sys_put_le32(test_period[i], out + 8 + i * 4);
    sys_put_le32(test_applied[i], out + 20 + i * 4);
    sys_put_le32(test_hz[i], out + 32 + i * 4);
    out[44 + i] = test_error[i] ? 1 : 0;
  }
  k_spin_unlock(&test_lock, key);
}
static void test_draw(void) {
  uint8_t mask = atomic_get(&test_mask);
  uint32_t ticks = atomic_get(&test_ticks);
  bool lit = false;
  gpio_pin_set_dt(&led_power, 0);
  for (unsigned i = 0; i < 3; ++i) {
    uint64_t hz = 0;
    int rc = pwm_get_cycles_per_sec(led[i].dev, led[i].channel, &hz);
    uint32_t period = (hz * led[i].period) / 1000000000ull;
    uint32_t pulse = mask & BIT(i) ? MIN(ticks, period) : 0;
    if (!rc && !pwm_active[i]) {
      rc = pm_device_runtime_get(led[i].dev);
      if (!rc)
        pwm_active[i] = true;
    }
    if (!rc)
      rc = pwm_set_cycles(led[i].dev, led[i].channel, period, pulse,
                          led[i].flags);
    lit |= !rc && pulse;
    k_spinlock_key_t key = k_spin_lock(&test_lock);
    test_period[i] = period;
    test_applied[i] = rc ? 0 : pulse;
    test_hz[i] = hz;
    test_error[i] = rc;
    k_spin_unlock(&test_lock, key);
  }
  gpio_pin_set_dt(&led_power, lit);
  atomic_set(&dark, !lit);
}
#endif

void indicator_set(enum state state) {
  if (!power_ready) {
    int rc = gpio_is_ready_dt(&led_power)
                 ? gpio_pin_configure_dt(&led_power, GPIO_OUTPUT_INACTIVE)
                 : -ENODEV;
#if defined(CONFIG_UART_CONSOLE)
    printk("NAPE LED power GPIOB2 init=%d\n", rc);
#endif
    if (rc)
      return;
    for (size_t i = 0; i < ARRAY_SIZE(led); ++i)
      if (device_is_ready(led[i].dev))
        pm_device_runtime_enable(led[i].dev);
    power_ready = true;
  }
  atomic_set(&requested_state, state);
  k_work_reschedule(&animation, K_NO_WAIT);
}
void indicator_rgb(const uint8_t rgb[3], bool blink) {
  uint32_t value = ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | rgb[2] |
                   (blink ? (1u << 24) : 0);
  if ((uint32_t)atomic_set(&custom_color, value) != value)
    k_work_reschedule(&animation, K_NO_WAIT);
}
void indicator_recovery(void) {
  atomic_set(&recovery, 1);
  indicator_set(OWNED);
}

static void draw(struct k_work *work) {
  ARG_UNUSED(work);
#ifdef NAPE_LED_TEST
  if (atomic_get(&test_enabled) && power_ready && !atomic_get(&recovery)) {
    test_draw();
    return;
  }
#endif
  static int previous = -1;
  static uint32_t started;
  enum state state = atomic_get(&requested_state);
  uint32_t now = k_uptime_get_32();
  if ((int)state != previous) {
    previous = state;
    started = now;
  }
  uint32_t elapsed = now - started;
  static uint32_t selection_started;
  static int last_custom = -1;
  int custom = atomic_get(&custom_color);
  bool blink = state == OWNED && !atomic_get(&recovery) && custom >= 0 &&
               (custom & (1u << 24));
  if (custom != last_custom) {
    selection_started = now;
    last_custom = custom;
  }
  uint8_t rgb[3];
  indicator_color(state, elapsed, rgb);
  if (atomic_get(&recovery)) {
    rgb[0] = rgb[2] = 0;
    rgb[1] = elapsed % 500 < 25 ? 160 : 0;
  } else if (state == OWNED && custom >= 0) {
    uint32_t color = custom;
    rgb[0] = color >> 16;
    rgb[1] = color >> 8;
    rgb[2] = color;
  }
  if (blink && (now - selection_started) % 125 >= 63)
    rgb[0] = rgb[1] = rgb[2] = 0;
  unsigned feedback_delay = 0;
#ifdef CONFIG_BT_RTL87X2G
  int pattern = atomic_get(&ble_pattern);
  if (state == OWNED && !atomic_get(&recovery) && pattern) {
    uint32_t age = now - (uint32_t)atomic_get(&ble_started);
    unsigned period = pattern == 4 ? 400 : 200;
    if (pattern == 4 || age < period * (unsigned)pattern) {
      unsigned phase = age % period;
      unsigned on_time = period / 2;
      rgb[0] = rgb[1] = 0;
      rgb[2] = phase < on_time ? 255 : 0;
      feedback_delay = phase < on_time ? on_time - phase : period - phase;
    } else {
      atomic_cas(&ble_pattern, pattern, 0);
    }
  }
#endif
  unsigned battery_delay = 0, battery_level = 1000;
  if (state == OWNED && !atomic_get(&recovery) && !feedback_delay && !blink &&
      !atomic_get(&foreground)) {
    uint32_t warning_age = now - (uint32_t)atomic_get(&warning_started);
    if (atomic_get(&warning) && warning_age < 300) {
      rgb[0] = 255;
      rgb[1] = rgb[2] = 0;
      battery_level = battery_warning_level(warning_age);
      battery_delay = 100 - warning_age % 100;
    } else {
      atomic_clear(&warning);
      /* Full profile feedback takes precedence; charging fills the dim/off
       * phase. */
      if (atomic_get(&charging)) {
        rgb[0] = rgb[2] = 0;
        rgb[1] = 255;
        uint32_t age = now - (uint32_t)atomic_get(&charge_started);
        battery_level = battery_charge_level(age);
        battery_delay = age % 4000 < 2500 ? 50 : 4000 - age % 4000;
      }
    }
  }
  bool lit = false;
  /* Cut the common supply before programming PWM. Keep it off throughout
   * sleep so peripheral restoration cannot produce a visible LED pulse. */
  atomic_clear(&dark);
  if (power_ready)
    gpio_pin_set_dt(&led_power, 0);
  /* LUT retains 16-bit duty precision after gamma, before timer quantization.
   */
  uint8_t gamma = atomic_get(&calibration_gamma);
  const uint16_t *curve = nape_led_gamma[gamma - 10];
  uint32_t scale = atomic_get(&calibration_scale);
  /* Recovery/protection colors stay visible even with user brightness zero. */
  bool calibrated = state == OWNED && !atomic_get(&recovery);
  /* One brightness snapshot for all channels. The input thread can change
   * dim/full mode while PWM calls yield; never mix levels within one color. */
  bool is_dim = calibrated && atomic_get(&dimmed) && !feedback_delay &&
                !battery_delay && !blink;
  uint32_t brightness = calibrated ? (scale & 255) * 10u : 1000;
  if (is_dim)
    brightness = MIN(brightness, (uint32_t)atomic_get(&dim_level));
  if (battery_delay)
    brightness = brightness * battery_level / 1000;
  uint8_t snapshot[48] = {'N', 'P', 'L', 'O', 1};
  snapshot[5] = is_dim;
  snapshot[6] = !!feedback_delay;
  snapshot[7] = blink;
  memcpy(snapshot + 8, rgb, 3);
  sys_put_le16(brightness, snapshot + 12);
  for (size_t i = 0; i < ARRAY_SIZE(led); ++i) {
    uint32_t gain = calibrated ? (scale >> (24 - 8 * i)) & 255 : 100;
    uint32_t duty = calibrated ? curve[rgb[i]] : rgb[i] * 257u;
    uint32_t pulse =
        ((uint64_t)led[i].period * duty * gain * brightness + 3276750000ull) /
        6553500000ull;
    int rc = device_is_ready(led[i].dev) ? 0 : -ENODEV;
    if (!rc && pulse) {
      if (!pwm_active[i]) {
        rc = pm_device_runtime_get(led[i].dev);
        if (!rc)
          pwm_active[i] = true;
      }
      if (!rc)
        rc = pwm_set_pulse_dt(&led[i], pulse);
      if (!rc)
        lit = true;
    } else if (!rc &&
               (pwm_active[i] || !IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME))) {
      /* With runtime PM disabled, untouched active-low pins start low.
       * Program zero even for channels that have never been lit. */
      rc = pwm_set_pulse_dt(&led[i], 0);
      if (!rc && pwm_active[i])
        rc = pm_device_runtime_put(led[i].dev);
      if (!rc)
        pwm_active[i] = false;
    }
    sys_put_le32(pulse, snapshot + 16 + 4 * i);
    sys_put_le32(led[i].period, snapshot + 28 + 4 * i);
    sys_put_le16(rc, snapshot + 40 + 2 * i);
  }
  k_spinlock_key_t output_key = k_spin_lock(&output_lock);
  memcpy(output_status, snapshot, 48);
  k_spin_unlock(&output_lock, output_key);
  if (power_ready && lit)
    gpio_pin_set_dt(&led_power, 1);
  atomic_set(&dark, !lit && !feedback_delay && !battery_delay && !blink);
  if (feedback_delay) {
    k_work_schedule(&animation, K_MSEC(feedback_delay));
  } else if (battery_delay) {
    k_work_schedule(&animation, K_MSEC(battery_delay));
  } else if (blink) {
    uint32_t phase = (now - selection_started) % 125;
    k_work_schedule(&animation, K_MSEC(phase < 63 ? 63 - phase : 125 - phase));
  } else if (state != CONFLICT &&
             (atomic_get(&recovery) || state != OWNED || custom < 0)) {
    uint32_t interval = atomic_get(&recovery) ? 25 : state == OWNED ? 20 : 250;
    uint32_t phase = blink ? now - selection_started : elapsed;
    k_work_schedule(&animation, K_MSEC(interval - phase % interval));
  }
}
