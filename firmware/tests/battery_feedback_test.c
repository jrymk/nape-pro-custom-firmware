#include "battery_feedback.h"
#include <assert.h>
#include <stdint.h>
int main(void) {
  struct battery_feedback s = {0};
  assert(!battery_feedback_warning(&s, -1, 0, 1, 0));
  assert(!battery_feedback_warning(&s, 16, 0, 1, 0));
  assert(!battery_feedback_warning(&s, 15, 0, 0, 0));
  assert(battery_feedback_warning(&s, 15, 0, 1, 0));
  assert(!battery_feedback_warning(&s, 15, 0, 1, 59999));
  assert(battery_feedback_warning(&s, 18, 0, 1, 60000));
  assert(!battery_feedback_warning(&s, 20, 0, 1, 120000));
  assert(!battery_feedback_warning(&s, 18, 0, 1, 120001));
  assert(!battery_feedback_warning(&s, 5, 1, 1, 120002));
  assert(battery_feedback_warning(&s, 5, 0, 1, UINT32_MAX - 100));
  assert(!battery_feedback_warning(&s, 5, 0, 1, 100));
  assert(battery_feedback_warning(&s, 5, 0, 1, 60000));
  assert(battery_warning_level(0) == 1000);
  assert(battery_warning_level(100) == 0);
  assert(battery_warning_level(200) == 1000);
  assert(battery_warning_level(300) == 0);
  assert(battery_charge_level(0) == 1000);
  assert(battery_charge_level(1500) == 500);
  assert(battery_charge_level(2500) == 0);
  assert(battery_charge_level(3999) == 0);
  assert(battery_charge_level(4000) == 1000);
  for (unsigned i = 501; i < 2500; i++)
    assert(battery_charge_level(i) <= battery_charge_level(i - 1));
}
