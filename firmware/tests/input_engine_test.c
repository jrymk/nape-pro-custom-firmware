#include "profile_config.h"
#include <assert.h>
#include <stdio.h>
static struct nape_input_event events[128];
static unsigned count;
static void emit(void *ctx, const struct nape_input_event *e) {
  (void)ctx;
  assert(count < 128);
  events[count++] = *e;
}
static unsigned actions(uint8_t kind, uint16_t code) {
  unsigned n = 0;
  for (unsigned i = 0; i < count; i++)
    n += events[i].kind == kind && events[i].code == code;
  return n;
}
int main(void) {
  struct nape_config c;
  struct nape_input e;
  nape_config_default(&c);
  struct nape_layer *l = &c.input.profile[0].layer[0];
  l->button[1] = l->button[0];
  assert(nape_input_init(&e, &c.input, 0, emit, NULL));
  nape_input_button(&e, 0, true, 0);
  nape_input_button(&e, 1, true, 0);
  nape_input_button(&e, 0, false, 1);
  assert(actions(NAPE_ACTION_DOWN, 1) == 1);
  assert(actions(NAPE_ACTION_UP, 1) == 0);
  nape_input_button(&e, 1, false, 1);
  assert(actions(NAPE_ACTION_UP, 1) == 1);
  /* Temporary settings are released out of order, revealing their owner. */
  l->button[0] = (struct nape_binding){.kind = NAPE_HOLD_DPI, .value = 800};
  l->button[1] = (struct nape_binding){.kind = NAPE_HOLD_DPI, .value = 1200};
  nape_input_button(&e, 0, true, 2);
  nape_input_button(&e, 1, true, 3);
  assert(nape_input_motion_settings(&e).dpi == 1200);
  nape_input_button(&e, 0, false, 4);
  assert(nape_input_motion_settings(&e).dpi == 1200);
  nape_input_button(&e, 1, false, 5);
  assert(nape_input_motion_settings(&e).dpi == 1600);
  /* Cancellation suppresses held selector release: no tap or ref underflow. */
  c.input.profile[0].selector_tap = 3;
  nape_input_button(&e, 6, true, 6);
  nape_input_cancel(&e);
  nape_input_button(&e, 6, false, 7);
  assert(e.layer_refs[7] == 0);
  assert(actions(NAPE_ACTION_DOWN, 3) == 0);
  /* Preview skips disabled profiles and commits on selector release. */
  c.input.profile[1].disabled = true;
  nape_input_button(&e, 6, true, 8);
  nape_input_wheel(&e, 1);
  assert(e.profile == 0 && e.preview == 2 && e.selecting);
  nape_input_button(&e, 6, false, 9);
  assert(e.profile == 2 && !e.selecting);
  puts("input: shared outputs, temporary owners and selector cancellation "
       "passed");
}
