#include "board_input.h"
#include <string.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/dt-bindings/gpio/realtek-rtl87x2g-gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
static const struct device *a, *b;
static const uint8_t pins[] = {16, 27, 26, 3, 31, 1, 4};
static const uint8_t banks[] = {0, 0, 0, 1, 0, 1, 1};
static int ring_previous, ring_count;
bool nape_recovery_chord(void) {
  const struct device *ga = DEVICE_DT_GET(DT_NODELABEL(gpioa));
  const struct device *gb = DEVICE_DT_GET(DT_NODELABEL(gpiob));
  if (!device_is_ready(ga) || !device_is_ready(gb))
    return true;
  if (gpio_pin_configure(
          ga, 31, GPIO_INPUT | GPIO_PULL_UP | RTL87X2G_GPIO_INPUT_PM_WAKEUP) ||
      gpio_pin_configure(
          gb, 1, GPIO_INPUT | GPIO_PULL_UP | RTL87X2G_GPIO_INPUT_PM_WAKEUP) ||
      gpio_pin_configure(
          gb, 4, GPIO_INPUT | GPIO_PULL_UP | RTL87X2G_GPIO_INPUT_PM_WAKEUP))
    return true;
  /* All three must remain held across a short settling/debounce interval. */
  k_busy_wait(100);
  for (unsigned i = 0; i < 5; i++) {
    if (gpio_pin_get(ga, 31) != 0 || gpio_pin_get(gb, 1) != 0 ||
        gpio_pin_get(gb, 4) != 0)
      return false;
    k_msleep(1);
  }
  return true;
}
int nape_buttons_init(void) {
  a = DEVICE_DT_GET(DT_NODELABEL(gpioa));
  b = DEVICE_DT_GET(DT_NODELABEL(gpiob));
  if (!device_is_ready(a) || !device_is_ready(b))
    return -ENODEV;
  for (unsigned i = 0; i < 7; i++) {
    int rc = gpio_pin_configure(banks[i] ? b : a, pins[i],
                                GPIO_INPUT | GPIO_PULL_UP |
                                    RTL87X2G_GPIO_INPUT_PM_WAKEUP);
    if (rc)
      return rc;
  }
  int rc =
      gpio_pin_configure(a, 17, GPIO_INPUT | RTL87X2G_GPIO_INPUT_PM_WAKEUP);
  if (!rc)
    rc = gpio_pin_configure(a, 18, GPIO_INPUT | RTL87X2G_GPIO_INPUT_PM_WAKEUP);
  if (!rc)
    rc = gpio_pin_configure(a, 10, GPIO_INPUT | RTL87X2G_GPIO_INPUT_PM_WAKEUP);
  if (!rc)
    rc = gpio_pin_configure(b, 22, GPIO_INPUT);
  if (rc)
    return rc;
  rc = gpio_pin_configure(
      b, 19, GPIO_INPUT | GPIO_PULL_UP | RTL87X2G_GPIO_INPUT_PM_WAKEUP);
  if (rc)
    return rc;
  rc = gpio_pin_configure(
      b, 20, GPIO_INPUT | GPIO_PULL_UP | RTL87X2G_GPIO_INPUT_PM_WAKEUP);
  if (rc)
    return rc;
  ring_previous = (gpio_pin_get(b, 19) > 0) | ((gpio_pin_get(b, 20) > 0) << 1);
  return 0;
}
uint8_t nape_buttons_read(void) {
  uint8_t mask = 0;
  for (unsigned i = 0; i < 7; i++)
    if (gpio_pin_get(banks[i] ? b : a, pins[i]) == 0)
      mask |= 1u << i;
  return mask;
}
bool nape_radio_switch(void) { return gpio_pin_get(a, 18) == 0; }
bool nape_bluetooth_switch(void) { return gpio_pin_get(a, 17) == 0; }
bool nape_external_power(void) { return a && gpio_pin_get(a, 10) == 0; }
bool nape_charging(void) { return b && gpio_pin_get(b, 22) == 0; }
int nape_ring_read(void) {
  static const int8_t table[16] = {0,  -1, 1, 0, 1, 0, 0,  -1,
                                   -1, 0,  0, 1, 0, 1, -1, 0};
  int now = (gpio_pin_get(b, 19) > 0) | ((gpio_pin_get(b, 20) > 0) << 1);
  if ((now ^ ring_previous) == 3)
    ring_count = 0;
  else
    ring_count += table[(ring_previous << 2) | now];
  ring_previous = now;
  int steps = ring_count / 4;
  ring_count -= steps * 4;
  return -steps; /* Physical clockwise is the positive/CW logical direction. */
}

/* Idle wake sources. Arm the opposite edge because this GPIO controller does
 * not support both-edge interrupts. Normal polling handles debounce/decoding.
 */
static struct gpio_callback wake_callbacks[2];
static struct k_sem *wake_signal;
static atomic_t wake_events[2], wake_pins[2];
void nape_input_wake_status(uint8_t out[48]) {
  memset(out, 0, 48);
  memcpy(out, "NPIW", 4);
  out[4] = 1;
  for (unsigned bank = 0; bank < 2; ++bank) {
    sys_put_le32(atomic_get(&wake_events[bank]), out + 8 + bank * 4);
    sys_put_le32(atomic_get(&wake_pins[bank]), out + 16 + bank * 4);
  }
}
static const uint32_t wake_masks[] = {BIT(6) | BIT(10) | BIT(16) | BIT(17) |
                                          BIT(18) | BIT(26) | BIT(27) | BIT(31),
                                      BIT(1) | BIT(3) | BIT(4) | BIT(19) |
                                          BIT(20)};
static void input_wake(const struct device *port, struct gpio_callback *cb,
                       gpio_port_pins_t pins) {
  ARG_UNUSED(cb);
  unsigned bank = port == b;
  atomic_inc(&wake_events[bank]);
  atomic_or(&wake_pins[bank], pins);
  /* Level wake must be masked until the input worker consumes the event. */
  for (unsigned pin = 0; pin < 32; pin++)
    if (pins & BIT(pin))
      gpio_pin_interrupt_configure(port, pin, GPIO_INT_DISABLE);
  k_sem_give(wake_signal);
}
int nape_input_wake_init(struct k_sem *signal) {
  wake_signal = signal;
  int rc = gpio_pin_configure(
      a, 6, GPIO_INPUT | GPIO_PULL_UP | RTL87X2G_GPIO_INPUT_PM_WAKEUP);
  if (rc)
    return rc;
  for (unsigned bank = 0; bank < 2; bank++) {
    gpio_init_callback(&wake_callbacks[bank], input_wake, wake_masks[bank]);
    rc = gpio_add_callback(bank ? b : a, &wake_callbacks[bank]);
    if (rc)
      return rc;
  }
  return 0;
}
int nape_input_wake_arm(bool enable) {
  int result = 0;
  for (unsigned bank = 0; bank < 2; bank++) {
    const struct device *port = bank ? b : a;
    for (unsigned pin = 0; pin < 32; pin++) {
      if (!(wake_masks[bank] & BIT(pin)))
        continue;
      gpio_flags_t flags = GPIO_INT_DISABLE;
      if (enable)
        flags = gpio_pin_get(port, pin) > 0 ? GPIO_INT_LEVEL_LOW
                                            : GPIO_INT_LEVEL_HIGH;
      int rc = gpio_pin_interrupt_configure(port, pin, flags);
      if (rc && !result)
        result = rc;
    }
  }
  return result;
}
bool nape_sensor_motion_pending(void) { return gpio_pin_get(a, 6) == 0; }
