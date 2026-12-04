/* Single input owner. Board drivers, action resolution and transports stay
 * separate. */
#include "runtime.h"
#ifdef NAPE_COMBINED
#include "radio_mode.h"
#endif
#include "board_input.h"
#include "indicator.h"
#include "motion_processor.h"
#include "nape_power.h"
#include "report_transport.h"
#include "scroll_report.h"
#include "service.h"
#include <app_version.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
static struct nape_config config;
static struct nape_input engine;
K_MUTEX_DEFINE(input_lock);
K_SEM_DEFINE(input_tick, 0, 1);
static void tick(struct k_timer *timer) {
  ARG_UNUSED(timer);
  k_sem_give(&input_tick);
}
K_TIMER_DEFINE(input_clock, tick, NULL);
static bool running, started, radio_on, sensor_ok;
static bool recovery, launched;
static bool preview_active;
static uint8_t pre_preview_profile;
static uint8_t raw, stable, buttons, keyboard[8], last_mode, last_orientation;
static uint32_t changed[7], samples, errors, unsupported;
static int sensor_result;
static uint16_t keys[7];
static int32_t dx, dy, wheel, pan;
static struct nape_motion_processor motion;
static struct nape_scroll_report scroll_report;
static atomic_t usb_epoch;
static atomic_val_t seen_epoch;
static bool seen_radio_link;
static uint16_t last_counts;
static bool mouse_dirty, key_dirty;
static bool external_power;
static uint16_t idle_latency;
static bool last_led_layer_change;
#ifdef CONFIG_BT_RTL87X2G
static bool bluetooth_round_hold;
#endif
static uint32_t led_started, led_duration_ms, led_feedback_ms;
static bool led_dim_allowed;
static uint8_t consumer;
static bool consumer_dirty;
static int32_t bounded(int32_t n) { return CLAMP(n, -1000000, 1000000); }
static int16_t take16(int32_t n) { return CLAMP(n, -32767, 32767); }
static void reports(void) {
  if (mouse_dirty || dx || dy || wheel || pan) {
    int16_t x = take16(dx), y = take16(dy);
    int32_t wm = radio_on ? 1 : nape_usb_scroll_multiplier(0),
            pm = radio_on ? 1 : nape_usb_scroll_multiplier(1);
    uint32_t now = k_uptime_get_32();
    int16_t w = nape_scroll_delta(wheel, wm, radio_on);
    int16_t p = nape_scroll_delta(pan, pm, radio_on);
    nape_scroll_select(&scroll_report, now, &w, &p);
    bool sent = (mouse_dirty || x || y || w || p) &&
                (radio_on ? nape_radio_mouse(buttons, x, y, w, p)
                          : nape_usb_mouse(buttons, x, y, w, p));
    if (sent) {
      dx -= x;
      dy -= y;
      wheel -= w * (120 / wm);
      pan -= p * (120 / pm);
      if (w || p)
        nape_scroll_sent(&scroll_report, now, w, p);
      mouse_dirty = false;
    }
  }
#ifdef NAPE_COMBINED
  if (radio_on) {
    if (key_dirty && nape_radio_keyboard(keyboard))
      key_dirty = false;
    if (consumer_dirty && nape_radio_consumer(consumer))
      consumer_dirty = false;
    return;
  }
#elif defined(CONFIG_BT_RTL87X2G)
  if (radio_on) {
    if (key_dirty && nape_ble_keyboard(keyboard))
      key_dirty = false;
    if (consumer_dirty && nape_ble_consumer(consumer))
      consumer_dirty = false;
    return;
  }
#endif
#ifndef CONFIG_BT_RTL87X2G
  if (radio_on) {
    if (key_dirty && nape_radio_keyboard(keyboard))
      key_dirty = false;
    if (consumer_dirty && nape_radio_consumer(consumer))
      consumer_dirty = false;
    return;
  }
#endif
  if (key_dirty && !radio_on && nape_usb_keyboard(keyboard))
    key_dirty = false;
  if (consumer_dirty && !radio_on && nape_usb_consumer(consumer))
    consumer_dirty = false;
}
static void color(bool layer_change) {
  indicator_dim(false);
  led_dim_allowed = false;
#ifdef CONFIG_BT_RTL87X2G
  if (bluetooth_round_hold) {
    led_duration_ms = 0;
    led_feedback_ms = 0;
    indicator_rgb((const uint8_t[3]){0}, false);
    return;
  }
#endif
  uint8_t rgb[3];
  bool layer_color = nape_input_color(&engine, rgb);
  bool held = (engine.physical & ~engine.suppressed) &
              (1u << engine.config->selector_button);
  last_led_layer_change = layer_change;
  bool layer = layer_color || (layer_change && !held && !engine.selecting);
  uint8_t seconds =
      layer ? config.layer_led_seconds : config.profile_led_seconds;
  if (!seconds)
    seconds = layer ? 3 : 5;
  bool skip_bright =
      layer_change && !held && !engine.selecting && config.dim_layer_switch;
  led_dim_allowed = skip_bright || (!external_power && seconds != 255);
  led_duration_ms = external_power || seconds == 255 ? 0 : seconds * 1000u;
  /* USB may keep the profile lit, but battery feedback still follows the
   * configured transient duration rather than an unrelated fixed timeout. */
  led_feedback_ms = seconds == 255 ? UINT32_MAX : seconds * 1000u;
  if (held || engine.selecting) {
    /* Profile selection is full brightness for the entire hold. Its timer
     * starts on release, not on the last wheel detent. */
    led_dim_allowed = false;
    led_duration_ms = 0;
  } else if (skip_bright) {
    led_duration_ms = 0;
    led_feedback_ms = 0;
    indicator_dim(true);
  }
  led_started = k_uptime_get_32();
  indicator_rgb(rgb, held && !engine.selecting);
}
static void action(uint16_t code, bool down) {
  if (code >= 1 && code <= 8) {
    if (down)
      buttons |= 1u << (code - 1);
    else
      buttons &= ~(1u << (code - 1));
    mouse_dirty = true;
  } else if (code >= 9 && code <= 12) {
    if (!down)
      return;
    if (code == 9)
      wheel = bounded(wheel + 120);
    if (code == 10)
      wheel = bounded(wheel - 120);
    if (code == 11)
      pan = bounded(pan - 120);
    if (code == 12)
      pan = bounded(pan + 120);
  } else if (code >= 0x4001 && code <= 0x4008) {
    uint8_t bit = 1u << (code - 0x4001);
    if (down)
      consumer |= bit;
    else
      consumer &= ~bit;
    consumer_dirty = true;
  } else if (code & 0x8000) {
    for (unsigned i = 0; i < 7; i++) {
      if (down && !keys[i]) {
        keys[i] = code;
        break;
      }
      if (!down && keys[i] == code) {
        keys[i] = 0;
        break;
      }
    }
    memset(keyboard, 0, 8);
    unsigned count = 0;
    for (unsigned i = 0; i < 7; i++)
      if (keys[i]) {
        keyboard[0] |= (keys[i] >> 7) & 255;
        uint8_t key = keys[i] & 127;
        if (!key)
          continue;
        bool exists = false;
        for (unsigned j = 0; j < count && j < 6; j++)
          exists |= keyboard[j + 2] == key;
        if (!exists && count < 6)
          keyboard[2 + count++] = key;
        else if (!exists) {
          memset(keyboard + 2, 1, 6);
          break;
        }
      }
    key_dirty = true;
  }
  reports();
}
static void event(void *ctx, const struct nape_input_event *e) {
  ARG_UNUSED(ctx);
  switch (e->kind) {
  case NAPE_ACTION_DOWN:
    action(e->code, true);
    break;
  case NAPE_ACTION_UP:
    action(e->code, false);
    break;
  case NAPE_WHEEL:
    if (radio_on ? nape_radio_connected() : nape_usb_ready()) {
      wheel = bounded(wheel + e->x * 120);
      pan = bounded(pan + e->y * 120);
    }
    break;
  case NAPE_MOTION: {
    if (radio_on ? !nape_radio_connected() : !nape_usb_ready())
      break;
    struct nape_motion_output out = nape_motion_process(
        &motion, e->code, nape_input_scroll_counts(&engine), e->x, e->y);
    dx = bounded(dx + out.x);
    dy = bounded(dy + out.y);
    wheel = bounded(wheel + out.wheel);
    pan = bounded(pan + out.pan);
    break;
  }
  case NAPE_CONTEXT_CHANGED:
  case NAPE_LAYER_CHANGED: {
    uint8_t mode = nape_input_motion_settings(&engine).mode;
    uint8_t orientation = nape_input_motion_settings(&engine).orientation;
    uint16_t counts = nape_input_scroll_counts(&engine);
    if (mode != last_mode || counts != last_counts ||
        orientation != last_orientation) {
      memset(&motion, 0, sizeof(motion));
      wheel = pan = 0;
      last_mode = mode;
      last_orientation = orientation;
      last_counts = counts;
    }
    color(e->kind == NAPE_LAYER_CHANGED);
    break;
  }
  case NAPE_PROFILE_PREVIEW:
  case NAPE_PROFILE_COMMIT:
    color(false);
    break;
  }
}
static void clear_input_locked(void) {
  if (running)
    nape_input_cancel(&engine);
  running = false;
  dx = dy = wheel = pan = 0;
  memset(&scroll_report, 0, sizeof(scroll_report));
  memset(&motion, 0, sizeof(motion));
  memset(keyboard, 0, 8);
  consumer = 0;
  memset(keys, 0, sizeof(keys));
  buttons = 0;
  mouse_dirty = key_dirty = consumer_dirty = true;
  reports();
}
void nape_runtime_pause(void) {
  k_mutex_lock(&input_lock, K_FOREVER);
  clear_input_locked();
  nape_radio_stop();
  radio_on = false;
  k_mutex_unlock(&input_lock);
  k_sem_give(&input_tick);
}
/* Caller holds input_lock, including profile choice and preview ownership. */
static void apply_locked(const struct nape_config *new_config,
                         uint8_t profile) {
  if (recovery)
    return;
  /* Rebinding must preserve either wireless editor's transport. USB save and
   * firmware update explicitly pause before entering their write phase. */
  clear_input_locked();
  config = *new_config;
  indicator_calibrate(config.led_gamma, config.led_gain, config.led_brightness);
  indicator_dim_config(config.dim_led_permille);
  running = nape_input_init(&engine, &config.input, profile, event, NULL);
  if (!running)
    return;
  if (started) {
    raw = stable = nape_buttons_read();
    engine.physical = stable;
    engine.suppressed = stable;
  }
  last_mode = nape_input_motion_settings(&engine).mode;
  last_orientation = nape_input_motion_settings(&engine).orientation;
  last_counts = nape_input_scroll_counts(&engine);
  color(false);
}
static uint8_t startup_profile(const struct nape_config *c) {
  int profile = c->initial_profile;
  if (profile == NAPE_START_LAST) {
    if (engine.config)
      profile = preview_active ? pre_preview_profile : engine.profile;
    else
      profile = nape_profile_history_load(nape_config_generation());
  }
  if (profile >= 0 && profile < NAPE_PROFILES &&
      !c->input.profile[profile].disabled)
    return profile;
  for (unsigned i = 0; i < NAPE_PROFILES; i++)
    if (!c->input.profile[i].disabled)
      return i;
  return 0;
}
void nape_runtime_apply(const struct nape_config *new_config) {
  k_mutex_lock(&input_lock, K_FOREVER);
  uint8_t profile = startup_profile(new_config);
  preview_active = false;
  apply_locked(new_config, profile);
  k_mutex_unlock(&input_lock);
  k_sem_give(&input_tick);
}
void nape_runtime_preview(const struct nape_config *new_config, bool enabled,
                          uint8_t profile) {
  k_mutex_lock(&input_lock, K_FOREVER);
  if (enabled && !preview_active)
    pre_preview_profile = engine.profile;
  if (profile == 255)
    profile = !enabled && preview_active ? pre_preview_profile : engine.profile;
  if (profile >= NAPE_PROFILES || new_config->input.profile[profile].disabled)
    profile = startup_profile(new_config);
  apply_locked(new_config, profile);
  preview_active = enabled;
  k_mutex_unlock(&input_lock);
  k_sem_give(&input_tick);
}
/* Called by the maintenance thread, which owns all flash transactions. Wait
 * for a settled selection and never persist an editor's temporary preview. */
void nape_runtime_poll(void) {
#ifdef NAPE_LED_TEST
  return; /* Calibration never persists profile state or starts the radio. */
#endif
  static uint8_t pending = NAPE_START_LAST;
  static uint32_t pending_generation, since;
  k_mutex_lock(&input_lock, K_FOREVER);
  bool sample_battery = running && !recovery;
#ifdef CONFIG_BT_RTL87X2G
  uint16_t latency = idle_latency;
#endif
  bool eligible = running && !recovery && !preview_active &&
                  !engine.selecting &&
                  config.initial_profile == NAPE_START_LAST;
  uint8_t profile = engine.profile;
  k_mutex_unlock(&input_lock);
  if (sample_battery) {
#ifdef CONFIG_BT_RTL87X2G
    if (!nape_ble_overnight() || nape_battery_busy())
      nape_battery_poll();
#else
    nape_battery_poll();
#endif
#ifdef CONFIG_BT_RTL87X2G
    nape_ble_power_poll(latency);
#endif
  }
  if (!eligible) {
    pending = NAPE_START_LAST;
    return;
  }
  uint32_t now = k_uptime_get_32(), generation = nape_config_generation();
  if (pending != profile || pending_generation != generation) {
    pending = profile;
    pending_generation = generation;
    since = now;
  } else if (now - since >= 750) {
    nape_profile_history_save(profile, generation);
    since = now;
  }
}
void nape_runtime_usb(bool ready) {
  nape_reports_usb(ready);
  atomic_inc(&usb_epoch);
}
void nape_runtime_recovery(void) { recovery = true; }
bool nape_runtime_is_recovery(void) { return recovery; }
void nape_runtime_status(uint8_t out[48]) {
  k_mutex_lock(&input_lock, K_FOREVER);
  memset(out, 0, 48);
  out[0] = 1;
  out[1] = running;
  out[2] = engine.profile;
  out[3] = stable;
  out[4] = nape_sensor_id();
  out[5] = radio_on;
  out[6] = last_mode;
  out[7] = nape_usb_ready();
  sys_put_le32(sensor_result, out + 8);
  sys_put_le32(samples, out + 12);
  sys_put_le32(errors, out + 16);
  sys_put_le32(unsupported, out + 20);
  if (engine.config)
    sys_put_le16(nape_input_motion_settings(&engine).dpi, out + 24);
  out[27] = recovery;
  sys_put_le32(k_uptime_get_32(), out + 28);
  out[40] = nape_usb_scroll_multiplier(0);
  out[41] = nape_usb_scroll_multiplier(1);
  out[42] = NAPE_CONFIG_VERSION;
  out[43] = preview_active;
#ifdef CONFIG_BT_RTL87X2G
#ifdef NAPE_COMBINED
  if (!nape_radio_is_ble()) {
    out[32] = 'R';
    out[33] = nape_ppt_parked() ? 2 : nape_radio_connected();
  } else
#endif
    nape_ble_diagnostics(out + 32);
#endif
  out[34] = nape_battery_percent() + 1; /* Zero until a valid sample. */
  out[35] = 0x80 | (external_power ? 1 : 0) |
            (external_power && nape_charging() ? 2 : 0);
  if (started)
    out[35] |=
        (nape_bluetooth_switch() ? 4 : 0) | (nape_radio_switch() ? 8 : 0);
  sys_put_le32(APP_VERSION_NUMBER, out + 44);
  out[26] = engine.toggled;
  for (unsigned i = 0; i < 8; i++)
    if (engine.layer_refs[i])
      out[26] |= 1u << i;
  k_mutex_unlock(&input_lock);
}
#if !defined(CONFIG_BT_RTL87X2G) || defined(NAPE_COMBINED)
static bool bond_valid(void) {
  uint32_t a = sys_get_le32(config.bond), b = sys_get_le32(config.bond + 8);
  return (a && a != UINT32_MAX) || (b && b != UINT32_MAX);
}
#endif
#ifdef CONFIG_BT_RTL87X2G
/* Round is pressed first (or in the same debounce sample). Only the numbered
 * press is consumed; its release stays consumed even if Round comes up first.
 */
static uint8_t slot_gesture(uint8_t before, uint8_t after, uint32_t now,
                            bool wheel) {
  static uint8_t captured, pending;
  static uint32_t since;
  const uint8_t round = BIT(6);
  uint8_t pressed = after & ~before & 7;
  if (radio_on && nape_bluetooth_switch() && (after & round) &&
      !(engine.suppressed & round) && !engine.selecting && pressed) {
    captured |= pressed;
    uint8_t numbers = after & ~round;
    pending =
        (numbers == pressed && (pressed & (pressed - 1)) == 0) ? pressed : 0;
    since = now;
    if (pending)
      indicator_ble_slot(pending == BIT(0)   ? 1
                         : pending == BIT(1) ? 2
                                             : 3,
                         false);
  }
  if (pending) {
    uint8_t chord = pending | round;
    unsigned slot = pending == BIT(0) ? 1 : pending == BIT(1) ? 2 : 3;
    if (!radio_on || !nape_bluetooth_switch() || wheel || (after & ~chord)) {
      pending = 0;
    } else if ((after & chord) != chord || now - since >= 3000) {
      nape_ble_select_slot(slot, now - since >= 3000);
      pending = 0;
    }
  }
  uint8_t consume = captured;
  captured &= after;
  return consume;
}
#endif
static void loop(void *a, void *b, void *c) {
  ARG_UNUSED(a);
  ARG_UNUSED(b);
  ARG_UNUSED(c);
  sensor_result = nape_buttons_init();
  if (sensor_result) {
    running = false;
    return;
  }
#ifdef NAPE_LED_TEST
  started = true;
  nape_led_test_loop();
  return;
#endif
  sensor_result = nape_sensor_init();
  sensor_ok = !sensor_result;
  started = true;
  bool wake_ready = nape_input_wake_init(&input_tick) == 0;
  bool sleeping = false;
  k_timer_start(&input_clock, K_MSEC(1), K_MSEC(1));
  uint32_t last_sample = 0;
  uint32_t power_checked = k_uptime_get_32() - 100;
  uint32_t last_activity = k_uptime_get_32();
  for (;;) {
    k_mutex_lock(&input_lock, K_FOREVER);
    nape_power_rest(false);
    uint16_t was_latency = idle_latency;
    bool was_powered = external_power;
    bool was_sleeping = sleeping;
    bool rest = false;
    if (running) {
      uint32_t now = k_uptime_get_32();
      if (now - power_checked >= 100) {
        power_checked = now;
        bool powered = nape_external_power();
        if (!powered && nape_usb_ready())
          nape_runtime_usb(false);
        if (powered != external_power) {
          external_power = powered;
          color(last_led_layer_change);
        }
      }
      if (led_duration_ms &&
          k_uptime_get_32() - led_started >= led_duration_ms) {
        led_duration_ms = 0;
      }
#ifdef NAPE_COMBINED
      bool want_ble = nape_bluetooth_switch();
      bool want_radio = want_ble || (bond_valid() && nape_radio_switch());
      if (want_radio)
        nape_radio_select(want_ble);
#elif defined(CONFIG_BT_RTL87X2G)
      /* The selector routes input. USB can charge and configure the device
       * throughout a Bluetooth connection. */
      bool want_radio = nape_bluetooth_switch();
#else
      bool want_radio =
          bond_valid() && nape_radio_switch() && !nape_usb_ready();
#endif
      if (want_radio != radio_on) {
        nape_input_cancel(&engine);
        reports();
        dx = dy = wheel = pan = 0;
        if (want_radio)
          radio_on = nape_radio_start(config.bond);
        else {
          nape_radio_stop();
          radio_on = false;
        }
        mouse_dirty = key_dirty = consumer_dirty = true;
      }
      bool link = nape_radio_connected();
      if ((!radio_on && seen_epoch != atomic_get(&usb_epoch)) ||
          (radio_on && link != seen_radio_link)) {
        nape_input_cancel(&engine);
        dx = dy = wheel = pan = 0;
        mouse_dirty = key_dirty = consumer_dirty = true;
      }
      seen_epoch = atomic_get(&usb_epoch);
      seen_radio_link = link;
      uint8_t next_raw = nape_buttons_read();
      uint8_t previous = stable;
      if (next_raw || next_raw != raw)
        last_activity = now;
      for (unsigned i = 0; i < 7; i++) {
        uint8_t bit = 1u << i;
        if ((next_raw ^ raw) & bit)
          changed[i] = now;
        if (((stable ^ next_raw) & bit) &&
            now - changed[i] >= config.debounce_ms) {
          stable ^= bit;
        }
      }
      raw = next_raw;
      int ring = nape_ring_read();
      uint8_t edges = previous ^ stable;
#ifdef CONFIG_BT_RTL87X2G
      uint8_t consumed = slot_gesture(previous, stable, now, ring != 0);
      edges &= ~consumed;
      if (consumed && ((previous | stable) & BIT(6)) && !bluetooth_round_hold) {
        bluetooth_round_hold = true;
        color(false);
      }
      if (consumed)
        engine.selector_used = true;
#endif
      for (unsigned i = 0; i < 7; ++i)
        if (edges & BIT(i))
          nape_input_button(&engine, i, !!(stable & BIT(i)), now);
#ifdef CONFIG_BT_RTL87X2G
      if (consumed)
        engine.selector_used = true;
      if (bluetooth_round_hold)
        ring = 0;
      if (!(stable & BIT(6)))
        bluetooth_round_hold = false;
#endif
      nape_input_tick(&engine, now);
      if (ring) {
        last_activity = now;
        nape_input_wheel(&engine, ring);
      }
      struct nape_motion_settings m = nape_input_motion_settings(&engine);
      uint32_t idle_ms =
          config.idle_steps_5s ? config.idle_steps_5s * 5000u : 5000u;
      idle_latency = 0;
      if (!external_power && config.idle_steps_5s != 63 &&
          now - last_activity >= idle_ms)
        idle_latency = now - last_activity >= MAX(60000u, idle_ms) ? 63 : 31;
      /* Light rest starts promptly; the configurable timeout still controls
       * BLE latency. Stop SPI polling while the sensor has no motion pending.
       * A bounded fallback catches missed edges and checks USB/selector state.
       */
      rest = wake_ready && !external_power && config.idle_steps_5s != 63 &&
             !raw && !stable && now - last_activity >= 3000;
      /* The fallback checks the motion pin; an empty SPI transaction is
       * unnecessary and may disturb the sensor's own automatic sleep. */
      bool sensor_due = !rest || nape_sensor_motion_pending();
      if (sensor_due && now - last_sample >= 1000u / m.report_hz) {
        last_sample = now;
        if (sensor_ok) {
          int16_t x, y;
          int rc = nape_sensor_dpi(m.dpi);
          if (!rc)
            rc = nape_sensor_read(&x, &y);
          if (rc) {
            errors++;
            sensor_result = rc;
          } else {
            samples++;
            if (x || y) {
              last_activity = now;
              rest = false;
              idle_latency = 0;
            }
            nape_input_motion(&engine, x, y);
          }
        }
        reports();
      }
    }
    if (rest != sleeping) {
      if (rest) {
        k_timer_stop(&input_clock);
        k_sem_reset(&input_tick);
        int rc = nape_input_wake_arm(true);
        if (!rc) {
          sleeping = true;
          /* Catch an input which changed while interrupts were being armed. */
          if (nape_buttons_read() != raw || nape_sensor_motion_pending())
            k_sem_give(&input_tick);
        } else {
          nape_input_wake_arm(false);
          wake_ready = false;
          k_timer_start(&input_clock, K_MSEC(1), K_MSEC(1));
        }
      } else {
        nape_input_wake_arm(false);
        k_timer_start(&input_clock, K_MSEC(1), K_MSEC(1));
        sleeping = false;
      }
    }
    /* Physical hold wins over idle dimming, including steady profile preview
     * after the wheel has been used. Bluetooth gestures keep their own overlay.
     */
    if (stable & BIT(engine.config->selector_button))
      indicator_dim(false);
    if (led_dim_allowed && !led_duration_ms &&
        !(engine.physical & BIT(engine.config->selector_button))) {
      uint8_t rgb[3] = {0};
      if (config.dim_led_permille && config.dim_led_seconds &&
          k_uptime_get_32() - last_activity < config.dim_led_seconds * 1000u)
        nape_input_color(&engine, rgb);
      indicator_dim(true);
      indicator_rgb(rgb, false);
    }
    bool overnight = false;
#ifdef CONFIG_BT_RTL87X2G
    bool was_overnight = nape_ble_overnight();
    overnight = nape_ble_set_overnight(
        running && nape_bluetooth_switch() && radio_on && sleeping && rest &&
        !external_power && indicator_is_dark() && !nape_battery_busy() &&
        k_uptime_get_32() - last_activity >= 60000u);
    if (was_overnight != overnight)
      nape_maintenance_wake();
#endif
#ifdef NAPE_COMBINED
    if (!nape_radio_is_ble()) {
      nape_ppt_idle(!external_power && rest && indicator_is_dark()
                        ? (k_uptime_get_32() - last_activity >= 60000u ? 2 : 1)
                        : 0);
      overnight = nape_ppt_parked();
    }
#endif
    indicator_battery(nape_battery_percent(), external_power, nape_charging(),
                      running && !sleeping,
                      engine.selecting ||
                          (stable & BIT(engine.config->selector_button)) ||
                          led_feedback_ms == UINT32_MAX ||
                          k_uptime_get_32() - led_started < led_feedback_ms);
    nape_power_rest(sleeping && rest);
    if (was_latency != idle_latency || was_powered != external_power ||
        was_sleeping != sleeping)
      nape_maintenance_wake();
    /* GPIO wakes input immediately. The fallback is housekeeping only;
     * preserve exact LED and idle-policy deadlines rather than polling 1 Hz. */
    uint32_t wait_ms = 5000;
    uint32_t age = k_uptime_get_32() - last_activity;
    uint32_t idle_ms =
        config.idle_steps_5s ? config.idle_steps_5s * 5000u : 5000u;
    if (age < idle_ms)
      wait_ms = MIN(wait_ms, idle_ms - age);
    uint32_t deep_ms = MAX(60000u, idle_ms);
    if (age < deep_ms)
      wait_ms = MIN(wait_ms, deep_ms - age);
    uint32_t dim_ms = config.dim_led_seconds * 1000u;
    if (led_dim_allowed && !led_duration_ms && dim_ms && age < dim_ms)
      wait_ms = MIN(wait_ms, dim_ms - age);
    if (led_duration_ms) {
      uint32_t led_age = k_uptime_get_32() - led_started;
      wait_ms = MIN(wait_ms,
                    led_age < led_duration_ms ? led_duration_ms - led_age : 1u);
    }
    k_mutex_unlock(&input_lock);
    /* Overnight has no input polling timer. USB, selector, buttons,
     * wheel and sensor motion remain armed as hardware wake sources. */
    int woke = k_sem_take(&input_tick, sleeping && !overnight
                                           ? K_MSEC(MAX(1u, wait_ms))
                                           : K_FOREVER);
    if (sleeping && !woke) {
      /* Give quadrature and debounce a full active window after any edge. */
      last_activity = k_uptime_get_32();
    }
  }
}
K_THREAD_DEFINE(input_worker, 4096, loop, NULL, NULL, NULL, 6, 0,
                SYS_FOREVER_MS);
void nape_runtime_start(void) {
  if (recovery)
    return;
  if (launched) {
    k_mutex_lock(&input_lock, K_FOREVER);
    bool active = running;
    k_mutex_unlock(&input_lock);
    if (!active)
      nape_config_cancel();
    return;
  }
  launched = true;
  nape_config_load(&config);
  nape_runtime_apply(&config);
  k_thread_start(input_worker);
}
