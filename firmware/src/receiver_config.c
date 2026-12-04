/* Stock raw-HID tunnel: 0x50/0x51, MD1R RX 0x0e / TX 0x8d, report 0, fixed
 * 32-byte reports. Three tagged fragments carry one existing 64-byte
 * maintenance packet. */
#include "receiver_config.h"
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
K_MSGQ_DEFINE(receiver_rx, 32, 8, 4);
K_MSGQ_DEFINE(receiver_tx, 35, 3, 4);
static atomic_t touched, seen, pending;
static atomic_t received, assembled, replied, transmitted;
void nape_receiver_status(uint8_t out[48]) {
  memset(out, 0, 48);
  sys_put_le32(atomic_get(&received), out);
  sys_put_le32(atomic_get(&assembled), out + 4);
  sys_put_le32(atomic_get(&replied), out + 8);
  sys_put_le32(atomic_get(&transmitted), out + 12);
  sys_put_le32(atomic_get(&pending), out + 16);
}
static uint16_t request_id, cached_id;
static struct packet cached_request, cached_reply;
static bool cached;
static void worker(struct k_work *work);
static K_WORK_DEFINE(receive_work, worker);
bool nape_ppt_config_recent(void) {
  return atomic_get(&seen) &&
         k_uptime_get_32() - (uint32_t)atomic_get(&touched) < 15000;
}
void nape_receiver_receive(const uint8_t data[32]) {
  if (data[0] != 0x7e || data[1] != 'N' || data[2] != 'P' || data[3] != 1 ||
      data[7] != 3 || data[6] > 2)
    return;
  atomic_inc(&received);
  atomic_set(&touched, k_uptime_get_32());
  atomic_set(&seen, 1);
  if (!k_msgq_put(&receiver_rx, data, K_NO_WAIT))
    k_work_submit(&receive_work);
}
bool nape_receiver_next(uint8_t pdu[35]) {
  if (k_msgq_get(&receiver_tx, pdu, K_NO_WAIT))
    return false;
  atomic_inc(&transmitted);
  return true;
}
void nape_receiver_reply(const struct packet *reply) {
  atomic_inc(&replied);
  cached_id = request_id;
  cached_reply = *reply;
  cached = true;
  k_msgq_purge(&receiver_tx);
  for (unsigned i = 0; i < 3; ++i) {
    uint8_t frame[35] = {0x51, 0x8d, 0, 0x7e, 'N', 'P', 1};
    sys_put_le16(request_id, frame + 7);
    frame[9] = i;
    frame[10] = 3;
    memcpy(frame + 11, (const uint8_t *)reply + i * 24, MIN(24, 64 - i * 24));
    k_msgq_put(&receiver_tx, frame, K_NO_WAIT);
  }
  atomic_clear(&pending);
}
static void worker(struct k_work *work) {
  static struct packet assembling;
  static uint16_t id;
  static uint8_t mask;
  static uint32_t last;
  uint8_t frame[32];
  while (!k_msgq_get(&receiver_rx, frame, K_NO_WAIT)) {
    uint32_t now = k_uptime_get_32();
    uint16_t next = sys_get_le16(frame + 4);
    if (next != id || now - last > 1000) {
      mask = 0;
      id = next;
    }
    last = now;
    unsigned part = frame[6];
    memcpy((uint8_t *)&assembling + part * 24, frame + 8,
           MIN(24, 64 - part * 24));
    mask |= BIT(part);
    if (mask != 7)
      continue;
    mask = 0;
    if (!atomic_cas(&pending, 0, 1))
      continue;
    atomic_inc(&assembled);
    request_id = id;
    if (cached && cached_id == id &&
        !memcmp(&assembling, &cached_request, sizeof(assembling))) {
      nape_receiver_reply(&cached_reply);
      continue;
    }
    /* Host serializes requests. Reject pipelining instead of mixing replies. */
    cached = false;
    cached_request = assembling;
    if (nape_receiver_submit(&assembling)) {
      struct packet error = assembling;
      error.len = 0;
      error.status = BAD_STATE;
      nape_receiver_reply(&error);
    }
  }
}
