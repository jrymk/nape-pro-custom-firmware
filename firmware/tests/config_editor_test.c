#include "config_editor.h"
#include <assert.h>
int main(void) {
  struct config_editor e = {0};
  struct packet p = {.op = 0x32, .session = 11};
  for (enum command_transport owner = COMMAND_USB; owner <= COMMAND_RECEIVER;
       owner++) {
    config_editor_record(&e, owner, 7, &p, true, UINT32_MAX - 100);
    assert(config_editor_allows(&e, owner, 7, &p));
    for (enum command_transport other = COMMAND_USB; other <= COMMAND_RECEIVER;
         other++)
      assert(config_editor_allows(&e, other, 7, &p) == (other == owner));
    p.session++;
    assert(!config_editor_allows(&e, owner, 7, &p));
    p.session--;
    assert(!config_editor_allows(&e, owner, 8, &p));
    assert(!config_editor_expired(&e, 14898));
    assert(config_editor_expired(&e, 14899));
    p.op = INFO;
    assert(config_editor_allows(&e, COMMAND_USB, 99, &p));
    config_editor_record(&e, COMMAND_USB, 99, &p, true, 5000);
    assert(e.transport == owner && e.link == 7);
    p.op = 0x34;
    config_editor_record(&e, owner, 7, &p, false, 6000);
    assert(config_editor_allows(&e, COMMAND_RECEIVER, 99, &p));
    p.op = 0x32;
  }
}
