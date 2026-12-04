#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Pure policy: callers own scheduling. Never add a periodic battery wake. */
struct battery_feedback {
  bool low, warned;
  uint32_t last_warning;
};
static inline bool battery_feedback_warning(struct battery_feedback *s,
                                            int percent, bool powered,
                                            bool awake, uint32_t now) {
  if (percent < 0 || powered) {
    s->low = s->warned = false;
    return false;
  }
  if (percent >= 20)
    s->low = s->warned = false;
  else if (percent <= 15)
    s->low = true;
  if (!s->low || !awake || (s->warned && now - s->last_warning < 60000u))
    return false;
  s->warned = true;
  s->last_warning = now;
  return true;
}
/* Two 100 ms flashes, separated by 100 ms. */
static inline unsigned battery_warning_level(uint32_t age) {
  return age < 300 && age % 200 < 100 ? 1000 : 0;
}
/* Hold green briefly, fade to black, then rest. A four-second cycle. */
static inline unsigned battery_charge_level(uint32_t age) {
  unsigned phase = age % 4000u;
  if (phase < 500)
    return 1000;
  return phase < 2500 ? (2500 - phase) / 2 : 0;
}
