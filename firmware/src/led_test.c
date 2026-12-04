/* Temporary bench tester: no HID input, radio, profile writes or LED timeout.
 * Keep a fixed polling baseline so subtracting the LED-off measurement is
 * useful. */
#include "board_input.h"
#include "indicator.h"
#include <zephyr/kernel.h>

void nape_led_test_loop(void) {
  const uint8_t colors[] = {1, 2, 4, 6, 5, 3}; /* 01..04, M1, M2: RGBCMY */
  uint32_t period = indicator_test_period();
  uint32_t ticks = MAX(1u, period / 100u); /* Start at 1% raw duty. */
  uint8_t mask = 1, raw = 0, stable = 0;
  uint32_t changed[7] = {0};
  bool on = true, round_turned = false;
  indicator_test_set(mask, ticks);
  for (;;) {
    uint32_t now = k_uptime_get_32();
    uint8_t next = nape_buttons_read(), previous = stable;
    for (unsigned i = 0; i < 7; ++i) {
      uint8_t bit = BIT(i);
      if ((raw ^ next) & bit)
        changed[i] = now;
      if (((stable ^ next) & bit) && now - changed[i] >= 5)
        stable ^= bit;
    }
    raw = next;
    uint8_t pressed = stable & ~previous;
    bool update = false;
    for (unsigned i = 0; i < 6; ++i)
      if (pressed & BIT(i)) {
        mask = colors[i];
        on = true;
        update = true;
      }
    if (pressed & BIT(6))
      round_turned = false;
    int wheel = nape_ring_read();
    if (wheel) {
      bool coarse = (raw | stable) & BIT(6);
      int step = coarse ? MAX(1u, period / 100u) : MAX(1u, period / 1000u);
      ticks = CLAMP((int)ticks + wheel * step, 0, (int)period);
      round_turned |= coarse;
      on = true;
      update = true;
    }
    if ((previous & BIT(6)) && !(stable & BIT(6)) && !round_turned) {
      on = !on;
      update = true;
    }
    if (update)
      indicator_test_set(mask, on ? ticks : 0);
    k_msleep(1);
  }
}
