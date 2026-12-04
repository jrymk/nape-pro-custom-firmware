/* Real service/codec/store with NOR semantics and injected torn writes. */
#include "profile_config.h"
#include "runtime.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <tinycrypt/sha256.h>
static uint8_t flash[0x100000], snapshot[0x100000];
static unsigned pauses, applies, previews, erases, writes;
static int fail_after = -1;
static struct nape_config applied;
static bool fails(void) { return fail_after >= 0 && fail_after-- == 0; }
bool board_layout_ok(void) { return true; }
bool board_read(uint32_t a, void *p, size_t n) {
  assert(a + n <= sizeof(flash));
  memcpy(p, flash + a, n);
  return true;
}
bool board_write(uint32_t a, const void *p, size_t n) {
  const uint8_t *bytes = p;
  bool fail = fails();
  writes++;
  for (size_t i = 0; i < (fail ? n / 2 : n); i++) {
    assert((flash[a + i] & bytes[i]) == bytes[i]);
    flash[a + i] &= bytes[i];
  }
  return !fail;
}
bool board_erase(uint32_t a) {
  assert(!(a % SECTOR));
  bool fail = fails();
  erases++;
  memset(flash + a, 255, fail ? SECTOR / 2 : SECTOR);
  return !fail;
}
void nape_runtime_pause(void) { pauses++; }
void nape_runtime_apply(const struct nape_config *c) {
  applies++;
  applied = *c;
}
void nape_runtime_preview(const struct nape_config *c, bool enabled,
                          uint8_t p) {
  (void)p;
  previews += enabled;
  applied = *c;
}
bool nape_runtime_is_recovery(void) { return false; }
void nape_runtime_status(uint8_t p[48]) { memset(p, 0, 48); }
void indicator_output_status(uint8_t p[48]) { memset(p, 0, 48); }
void nape_input_wake_status(uint8_t p[48]) { memset(p, 0, 48); }
void nape_sensor_power_status(uint8_t p[48]) { memset(p, 0, 48); }
static struct packet call(uint8_t op, uint32_t offset, const void *p,
                          uint8_t n) {
  struct packet in = {.magic = {'N', 'P'},
                      .version = 1,
                      .session = 123,
                      .op = op,
                      .offset = offset,
                      .len = n},
                out;
  if (n)
    memcpy(in.data, p, n);
  service_handle(&in, &out, false);
  return out;
}
static void put32(uint8_t *p, uint32_t n) {
  for (unsigned i = 0; i < 4; i++)
    p[i] = n >> (8 * i);
}
static void stage(const uint8_t *wire, bool preview) {
  uint8_t crc[4];
  put32(crc, nape_crc32(wire, NAPE_CONFIG_SIZE));
  assert(call(preview ? 0x36 : 0x32, NAPE_CONFIG_SIZE, crc, 4).status == OK);
  for (unsigned i = 0; i < NAPE_CONFIG_SIZE; i += 48) {
    unsigned n = NAPE_CONFIG_SIZE - i;
    if (n > 48)
      n = 48;
    assert(call(0x33, i, wire + i, n).status == OK);
  }
}
int main(int argc, char **argv) {
  memset(flash, 255, sizeof(flash));
  service_boot();
  assert(service_storage_state() == PROTECTED);
  for (unsigned i = 0; i < USER_LEN; i += 48) {
    uint8_t n = USER_LEN - i < 48 ? USER_LEN - i : 48;
    assert(call(READ_USER, i, &n, 1).status == OK);
  }
  struct packet hash = call(SNAPSHOT_HASH, 0, NULL, 0);
  assert(hash.status == OK);
  assert(call(ADOPT, 0, hash.data, 32).status == OK);
  struct nape_config c, loaded;
  nape_config_load(&c);
  uint8_t wire[NAPE_CONFIG_SIZE];
  nape_config_encode(wire, &c);
  if (argc == 2) {
    FILE *f = fopen(argv[1], "wb");
    assert(f && fwrite(wire, 1, sizeof(wire), f) == sizeof(wire));
    fclose(f);
  }
  stage(wire, false);
  /* Invalid replacement must preserve both the original bytes and transfer. */
  uint8_t invalid[5] = {0, 0, 0, 0, 8};
  assert(call(0x36, NAPE_CONFIG_SIZE, invalid, 5).status == BAD_PACKET);
  assert(nape_config_transfer_active());
  assert(call(READ_USER, 0, (uint8_t[]){48}, 1).status == BAD_STATE);
  assert(call(0x34, 0, NULL, 0).status == OK);
  assert(nape_config_load(&loaded) && loaded.input.profile[0].report_hz == 500);
  memcpy(snapshot, flash, sizeof(flash));
  c.input.profile[0].report_hz = 1000;
  nape_config_encode(wire, &c);
  for (int fault = 0; fault < 5; fault++) {
    memcpy(flash, snapshot, sizeof(flash));
    service_reset();
    assert(nape_config_load(&loaded));
    stage(wire, false);
    fail_after = fault;
    assert(call(0x34, 0, NULL, 0).status == IO_ERROR);
    fail_after = -1;
    service_boot();
    assert(nape_config_load(&loaded));
    assert(loaded.input.profile[0].report_hz == 500);
  }
  unsigned before = erases + writes;
  stage(wire, true);
  assert(call(0x37, 0, NULL, 0).status == OK);
  assert(previews && applied.input.profile[0].report_hz == 1000);
  nape_config_cancel();
  assert(applied.input.profile[0].report_hz == 500);
  assert(before == erases + writes);
  before = pauses;
  assert(call(FW_BEGIN, 0, hash.data, 32).status == BAD_PACKET);
  assert(call(RESTORE_BEGIN, 0, invalid, 5).status == BAD_PACKET);
  assert(before == pauses);
  stage(wire, false);
  assert(call(0x34, 0, NULL, 0).status == OK);
  assert(nape_config_load(&loaded) &&
         loaded.input.profile[0].report_hz == 1000);
  puts("storage: torn writes, preview, cancellation and invalid commands "
       "passed");
}
