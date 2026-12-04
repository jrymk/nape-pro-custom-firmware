/* Encrypted profile editing over GATT. USB and GATT use the same command
 * worker. */
#include "ble_config.h"
#include <string.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>

#define CONFIG_UUID(id)                                                        \
  BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xbe073700 + (id), 0x5863, 0x49ba,    \
                                         0xb89e, 0x14998ae130bd))
#define HEADER                                                                 \
  9 /* opcode, session and offset; payload size follows from write length */
static struct k_spinlock lock;
static uint32_t generation = 1;
static uint8_t received;
static bool pending, ready;
static atomic_t last_access;
bool nape_ble_config_recent(void) {
  uint32_t last = atomic_get(&last_access);
  k_spinlock_key_t key = k_spin_lock(&lock);
  bool busy = pending;
  k_spin_unlock(&lock, key);
  return busy || (last && k_uptime_get_32() - last < 15000u);
}
static struct bt_conn *reply_conn;
static void notify_reply(struct bt_conn *conn, const struct packet *reply);
static union {
  uint8_t command[HEADER + 48];
  struct packet reply;
} buffer;

uint32_t nape_ble_config_generation(void) {
  k_spinlock_key_t key = k_spin_lock(&lock);
  uint32_t current = generation;
  k_spin_unlock(&lock, key);
  return current;
}
static void disconnected(struct bt_conn *conn, uint8_t reason) {
  k_spinlock_key_t key = k_spin_lock(&lock);
  if (++generation == 0)
    generation = 1;
  pending = ready = false;
  if (reply_conn) {
    bt_conn_unref(reply_conn);
    reply_conn = NULL;
  }
  received = 0;
  k_spin_unlock(&lock, key);
}
BT_CONN_CB_DEFINE(config_callbacks) = {.disconnected = disconnected};

static ssize_t read_capacity(struct bt_conn *conn,
                             const struct bt_gatt_attr *attr, void *out,
                             uint16_t len, uint16_t offset) {
  atomic_set(&last_access, k_uptime_get_32());
  /* ATT write header and one fragment-position byte. */
  uint8_t value[] = {MIN(sizeof(buffer.command), bt_gatt_get_mtu(conn) - 4u),
                     bt_gatt_get_mtu(conn) >= sizeof(struct packet) + 3u};
  return bt_gatt_attr_read(conn, attr, out, len, offset, value, sizeof(value));
}
static ssize_t write_fragment(struct bt_conn *conn,
                              const struct bt_gatt_attr *attr, const void *data,
                              uint16_t len, uint16_t offset, uint8_t flags) {
  atomic_set(&last_access, k_uptime_get_32());
  const uint8_t *bytes = data;
  if (offset || flags || len < 2)
    return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
  uint8_t pos = bytes[0] & 0x7f;
  bool final = bytes[0] & 0x80;
  if (pos + len - 1 > sizeof(buffer.command))
    return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);

  struct packet request = {.magic = {'N', 'P'}, .version = 1};
  k_spinlock_key_t key = k_spin_lock(&lock);
  if (pending || (pos && pos != received)) {
    k_spin_unlock(&lock, key);
    return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
  }
  ready = false;
  memcpy(buffer.command + pos, bytes + 1, len - 1);
  received = pos + len - 1;
  if (!final) {
    k_spin_unlock(&lock, key);
    return len;
  }
  if (received < HEADER) {
    received = 0;
    k_spin_unlock(&lock, key);
    return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
  }
  request.op = buffer.command[0];
  request.session = sys_get_le32(buffer.command + 1);
  request.offset = sys_get_le32(buffer.command + 5);
  request.len = received - HEADER;
  memcpy(request.data, buffer.command + HEADER, request.len);
  received = 0;
  pending = true;
  if (reply_conn)
    bt_conn_unref(reply_conn);
  reply_conn = bt_conn_ref(conn);
  uint32_t link = generation;
  k_spin_unlock(&lock, key);
  if (nape_ble_config_submit(&request, link)) {
    key = k_spin_lock(&lock);
    if (link == generation)
      pending = false;
    k_spin_unlock(&lock, key);
    return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
  }
  return len;
}
void nape_ble_config_reply(uint32_t link, const struct packet *reply) {
  struct bt_conn *conn = NULL;
  k_spinlock_key_t key = k_spin_lock(&lock);
  if (link == generation && pending) {
    buffer.reply = *reply;
    conn = reply_conn;
    reply_conn = NULL;
    pending = false;
    ready = true;
  }
  k_spin_unlock(&lock, key);
  if (conn) {
    notify_reply(conn, reply);
    bt_conn_unref(conn);
  }
}
static ssize_t read_reply(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                          void *out, uint16_t len, uint16_t offset) {
  atomic_set(&last_access, k_uptime_get_32());
  k_spinlock_key_t key = k_spin_lock(&lock);
  uint16_t size = ready ? offsetof(struct packet, data) + buffer.reply.len : 0;
  ssize_t n =
      bt_gatt_attr_read(conn, attr, out, len, offset, &buffer.reply, size);
  k_spin_unlock(&lock, key);
  return n;
}
BT_GATT_SERVICE_DEFINE(
    zz_nape_config, BT_GATT_PRIMARY_SERVICE(CONFIG_UUID(0)),
    BT_GATT_CHARACTERISTIC(CONFIG_UUID(1),
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_READ_ENCRYPT |
                               BT_GATT_PERM_WRITE_ENCRYPT,
                           read_capacity, write_fragment, NULL),
    BT_GATT_CHARACTERISTIC(CONFIG_UUID(2),
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, read_reply, NULL, NULL),
    BT_GATT_CCC(NULL, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT));

static void notify_reply(struct bt_conn *conn, const struct packet *reply) {
  size_t len = offsetof(struct packet, data) + reply->len;
  if (bt_gatt_get_mtu(conn) >= sizeof(struct packet) + 3u &&
      bt_gatt_is_subscribed(conn, &zz_nape_config.attrs[4], BT_GATT_CCC_NOTIFY))
    bt_gatt_notify(conn, &zz_nape_config.attrs[4], reply, len);
}
