/* Encrypted HID input. One active connection, three selectable host slots. */
#ifdef NAPE_COMBINED
#include "radio_mode.h"
#define nape_radio_start nape_bt_start
#define nape_radio_stop nape_bt_stop
#define nape_radio_connected nape_bt_connected
#define nape_radio_mouse nape_bt_mouse
#endif
#include "ble_config.h"
#include "board_input.h"
#include "hid_key_reports.h"
#include "indicator.h"
#include "nape_power.h"
#include "patch_header_check.h"
#include "report_transport.h"
#include "rom_api_for_zephyr.h"
#include "vector_table.h"
#include <soc.h>
#include <string.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/byteorder.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>

static atomic_t requested, subscribed, suspended, overnight;
static atomic_t overnight_entries, overnight_entered, overnight_woke;
/* USB can open a short discovery window without routing pointer input to BLE.
 */
static atomic_t discovery_until;
static int32_t discovery_remaining(void) {
  uint32_t end = atomic_get(&discovery_until);
  int32_t ms = (int32_t)(end - k_uptime_get_32());
  if (!end || ms > 0)
    return end ? ms : 0;
  atomic_cas(&discovery_until, end, 0);
  return 0;
}
/* Retain the last radio milestone when USB takes over for diagnostics. */
enum ble_stage {
  BLE_IDLE,
  BLE_PHY,
  BLE_ROM,
  BLE_HOST,
  BLE_ADVERTISE,
  BLE_LINK,
  BLE_INPUT,
  BLE_ENCRYPTED,
  BLE_SECURITY_FAILED
};
static atomic_t stage, last_error;
void nape_ble_diagnostics(uint8_t out[8]) {
  out[0] = 'B';
  out[1] = atomic_get(&stage);
  sys_put_le32(atomic_get(&last_error), out + 4);
}
K_SEM_DEFINE(mode_changed, 0, 1);
static atomic_t slot_command, active_id = ATOMIC_INIT(-1), pair_until;
static struct {
  uint8_t slot, first_replaced;
} selection = {.slot = 1};

void nape_ble_select_slot(unsigned slot, bool pair) {
  if (slot >= 1 && slot <= 3) {
    atomic_set(&slot_command, slot | (pair ? 4 : 0));
    k_sem_give(&mode_changed);
  }
}

static int32_t pairing_remaining(void) {
  uint32_t end = atomic_get(&pair_until);
  return end ? MAX(0, (int32_t)(end - k_uptime_get_32())) : 0;
}

bool nape_ble_overnight(void) { return atomic_get(&overnight); }
bool nape_ble_set_overnight(bool sleep) {
  sleep = sleep && !pairing_remaining() && !discovery_remaining() &&
          !atomic_get(&slot_command) && !nape_ble_config_recent();
  if (atomic_set(&overnight, sleep) != sleep) {
    if (sleep) {
      atomic_inc(&overnight_entries);
      atomic_set(&overnight_entered, k_uptime_get_32());
    } else {
      atomic_set(&overnight_woke, k_uptime_get_32());
    }
    k_sem_give(&mode_changed);
  }
  return sleep;
}
void nape_ble_overnight_status(uint8_t out[12]) {
  sys_put_le32(atomic_get(&overnight_entries), out);
  sys_put_le32(atomic_get(&overnight_entered), out + 4);
  sys_put_le32(atomic_get(&overnight_woke), out + 8);
}
static int load_slot(const char *key, size_t len, settings_read_cb read,
                     void *arg, void *unused) {
  uint8_t data[2];
  if (!key && len == sizeof(data) && read(arg, data, len) == sizeof(data) &&
      data[0] >= 1 && data[0] <= 3 && data[1] <= 1) {
    selection.slot = data[0];
    selection.first_replaced = data[1];
  }
  return 0;
}

static uint8_t slot_identity(void) {
  return selection.slot == 1 && !selection.first_replaced ? BT_ID_DEFAULT
                                                          : selection.slot;
}

/* Never reset identity zero: Zephyr reserves it, and existing installs have
 * their original host bonded there. First re-pair of slot 1 moves it to id 1.
 */
static int select_slot(unsigned slot, bool pair) {
  size_t count;
  bt_id_get(NULL, &count);
  if (pair) {
    if (slot < count) {
      int rc = bt_id_reset(slot, NULL, NULL);
      if (rc < 0)
        return rc;
    } else {
      while (count <= slot) {
        int rc = bt_id_create(NULL, NULL);
        if (rc < 0)
          return rc;
        count = rc + 1;
      }
    }
  }
  uint8_t first_replaced = selection.first_replaced || (slot == 1 && pair);
  if (slot != selection.slot || first_replaced != selection.first_replaced) {
    const uint8_t record[] = {slot, first_replaced};
    int rc = settings_save_one("nape/ble_slot", record, sizeof(record));
    if (rc)
      return rc;
    bool retire_original = first_replaced && !selection.first_replaced;
    selection.slot = slot;
    selection.first_replaced = first_replaced;
    if (retire_original) {
      rc = bt_unpair(BT_ID_DEFAULT, NULL);
      if (rc)
        return rc;
    }
  }
  return 0;
}

struct peer_check {
  const bt_addr_le_t *address;
  bool found;
};
static void check_bond(const struct bt_bond_info *info, void *arg) {
  struct peer_check *peer = arg;
  if (!peer->address || bt_addr_le_eq(&info->addr, peer->address))
    peer->found = true;
}
static bool has_bond(uint8_t id, const bt_addr_le_t *address) {
  struct peer_check peer = {.address = address};
  bt_foreach_bond(id, check_bond, &peer);
  return peer.found;
}
static bool selected_link(struct bt_conn *conn) {
  struct bt_conn_info info;
  return !bt_conn_get_info(conn, &info) && info.id == atomic_get(&active_id);
}
static enum bt_security_err
pairing_accept(struct bt_conn *conn, const struct bt_conn_pairing_feat *feat) {
  return selected_link(conn) && pairing_remaining()
             ? BT_SECURITY_ERR_SUCCESS
             : BT_SECURITY_ERR_PAIR_NOT_ALLOWED;
}
static void pairing_complete(struct bt_conn *conn, bool bonded) {
  if (bonded && selected_link(conn)) {
    atomic_clear(&pair_until);
    indicator_ble_pairing_end();
    k_sem_give(&mode_changed);
  }
}
static const struct bt_conn_auth_cb pairing_auth = {.pairing_accept =
                                                        pairing_accept};
static struct bt_conn_auth_info_cb pairing_info = {.pairing_complete =
                                                       pairing_complete};
void nape_ble_discover(void) {
#ifdef NAPE_COMBINED
  if (!nape_radio_is_ble())
    return;
#endif
  atomic_set(&discovery_until, k_uptime_get_32() + 60000u);
  k_sem_give(&mode_changed);
}
static const uint8_t map[] = {
    0x05, 1, 0x09, 2, 0xa1, 1, 0x85, 1, 0x09, 1, 0xa1, 0,
    /* Eight buttons and two signed 16-bit relative axes. */
    0x05, 9, 0x19, 1, 0x29, 8, 0x15, 0, 0x25, 1, 0x75, 1, 0x95, 8, 0x81, 2,
    0x05, 1, 0x09, 0x30, 0x09, 0x31, 0x16, 1, 0x80, 0x26, 0xff, 0x7f, 0x75, 16,
    0x95, 2, 0x81, 6,
    /* Vertical wheel and horizontal AC Pan in detents. */
    0x15, 0x81, 0x25, 0x7f, 0x75, 8, 0x95, 1, 0x09, 0x38, 0x81, 6, 0x05, 0x0c,
    0x0a, 0x38, 2, 0x81, 6, 0xc0, 0xc0, NAPE_HID_KEY_REPORTS};
static uint8_t info[] = {0x11, 1, 0, 2}, reference[] = {1, 1};
static atomic_t last_buttons, keyboard_subscribed, consumer_subscribed;

#define READ_BYTES(name, data)                                                 \
  static ssize_t name(struct bt_conn *c, const struct bt_gatt_attr *a,         \
                      void *out, uint16_t len, uint16_t off) {                 \
    return bt_gatt_attr_read(c, a, out, len, off, data, sizeof(data));         \
  }
READ_BYTES(read_info, info)
READ_BYTES(read_map, map)
READ_BYTES(read_ref, reference)
static ssize_t read_input(struct bt_conn *c, const struct bt_gatt_attr *a,
                          void *out, uint16_t len, uint16_t off) {
  uint8_t value[7] = {atomic_get(&last_buttons)};
  return bt_gatt_attr_read(c, a, out, len, off, value, sizeof(value));
}
static void ccc(const struct bt_gatt_attr *a, uint16_t value) {
  atomic_set(&subscribed, value == BT_GATT_CCC_NOTIFY);
  if (value == BT_GATT_CCC_NOTIFY)
    atomic_set(&stage, BLE_INPUT);
}
static ssize_t control(struct bt_conn *c, const struct bt_gatt_attr *a,
                       const void *data, uint16_t len, uint16_t off,
                       uint8_t flags) {
  if (off || len != 1 || *(const uint8_t *)data > 1)
    return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
  atomic_set(&suspended, *(const uint8_t *)data == 0);
  return len;
}
/* Keep existing mouse handles stable when adding input reports. */
enum { MOUSE_VALUE = 6, KEYBOARD_VALUE = 12, CONSUMER_VALUE = 16 };
struct key_input {
  uint8_t id, size;
  uint8_t value[8];
};
static struct key_input keyboard_input = {.id = 2, .size = 8};
static struct key_input consumer_input = {.id = 4, .size = 1};
static struct k_spinlock report_lock;
static ssize_t read_key_input(struct bt_conn *conn,
                              const struct bt_gatt_attr *attr, void *buf,
                              uint16_t len, uint16_t offset) {
  const struct key_input *report = attr->user_data;
  uint8_t snapshot[8];
  k_spinlock_key_t key = k_spin_lock(&report_lock);
  memcpy(snapshot, report->value, report->size);
  k_spin_unlock(&report_lock, key);
  return bt_gatt_attr_read(conn, attr, buf, len, offset, snapshot,
                           report->size);
}
static ssize_t read_key_ref(struct bt_conn *conn,
                            const struct bt_gatt_attr *attr, void *buf,
                            uint16_t len, uint16_t offset) {
  const struct key_input *report = attr->user_data;
  uint8_t ref[] = {report->id, 1};
  return bt_gatt_attr_read(conn, attr, buf, len, offset, ref, sizeof(ref));
}
static void keyboard_ccc(const struct bt_gatt_attr *attr, uint16_t value) {
  atomic_set(&keyboard_subscribed, value == BT_GATT_CCC_NOTIFY);
}
static void consumer_ccc(const struct bt_gatt_attr *attr, uint16_t value) {
  atomic_set(&consumer_subscribed, value == BT_GATT_CCC_NOTIFY);
}
#define KEY_INPUT(report, changed)                                             \
  BT_GATT_CHARACTERISTIC(                                                      \
      BT_UUID_HIDS_REPORT, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,            \
      BT_GATT_PERM_READ_ENCRYPT, read_key_input, NULL, &(report)),             \
      BT_GATT_CCC(changed,                                                     \
                  BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),     \
      BT_GATT_DESCRIPTOR(BT_UUID_HIDS_REPORT_REF, BT_GATT_PERM_READ_ENCRYPT,   \
                         read_key_ref, NULL, &(report))
BT_GATT_SERVICE_DEFINE(
    hid_service, BT_GATT_PRIMARY_SERVICE(BT_UUID_HIDS),
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_INFO, BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ_ENCRYPT, read_info, NULL, NULL),
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT_MAP, BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ_ENCRYPT, read_map, NULL, NULL),
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, read_input, NULL, NULL),
    BT_GATT_CCC(ccc, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
    BT_GATT_DESCRIPTOR(BT_UUID_HIDS_REPORT_REF, BT_GATT_PERM_READ_ENCRYPT,
                       read_ref, NULL, NULL),
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_CTRL_POINT,
                           BT_GATT_CHRC_WRITE_WITHOUT_RESP,
                           BT_GATT_PERM_WRITE_ENCRYPT, NULL, control, NULL),
    KEY_INPUT(keyboard_input, keyboard_ccc),
    KEY_INPUT(consumer_input, consumer_ccc));
static ssize_t read_level(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                          void *buf, uint16_t len, uint16_t offset) {
  int level = nape_battery_percent();
  if (level < 0)
    return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
  uint8_t value = level;
  return bt_gatt_attr_read(conn, attr, buf, len, offset, &value, sizeof(value));
}
static atomic_t battery_subscribed;
static void battery_ccc(const struct bt_gatt_attr *attr, uint16_t value) {
  atomic_set(&battery_subscribed, value == BT_GATT_CCC_NOTIFY);
}
BT_GATT_SERVICE_DEFINE(
    battery_service, BT_GATT_PRIMARY_SERVICE(BT_UUID_BAS),
    BT_GATT_CHARACTERISTIC(BT_UUID_BAS_BATTERY_LEVEL,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ, read_level, NULL, NULL),
    BT_GATT_CCC(battery_ccc, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE));

static void notify_battery(void) {
  static int last = -1;
  int level = nape_battery_percent();
  if (!atomic_get(&battery_subscribed)) {
    last = -1;
    return;
  }
  if (level < 0 || level == last)
    return;
  uint8_t value = level;
  if (!bt_gatt_notify(NULL, &battery_service.attrs[2], &value, sizeof(value)))
    last = level;
}
/* Keep the connection open. Peripheral latency permits skipping quiet
 * connection events: latency 31 for short pauses, 63 for prolonged idle.
 * Both keep the link connected. The central has final say. */
/* Keep accepted parameters across USB reconnection for power diagnostics. */
static atomic_t accepted_interval, accepted_latency, accepted_timeout;
static atomic_t param_result, param_latency, param_updates;
static atomic_t idle_interval, idle_latency, idle_updates;
static void parameters_updated(struct bt_conn *conn, uint16_t interval,
                               uint16_t latency, uint16_t timeout) {
  ARG_UNUSED(conn);
  atomic_set(&accepted_interval, interval);
  atomic_set(&accepted_latency, latency);
  atomic_set(&accepted_timeout, timeout);
  atomic_inc(&param_updates);
  if (atomic_get(&param_latency)) {
    atomic_set(&idle_interval, interval);
    atomic_set(&idle_latency, latency);
    atomic_inc(&idle_updates);
  }
}
void nape_ble_power_status(uint8_t out[48]) {
  memset(out, 0, 48);
  memcpy(out, "NPBP", 4);
  out[4] = 1;
  sys_put_le32(atomic_get(&accepted_interval), out + 8);
  sys_put_le32(atomic_get(&accepted_latency), out + 12);
  sys_put_le32(atomic_get(&accepted_timeout), out + 16);
  sys_put_le32(atomic_get(&param_result), out + 20);
  sys_put_le32(atomic_get(&param_latency), out + 24);
  sys_put_le32(atomic_get(&param_updates), out + 28);
  sys_put_le32(atomic_get(&idle_interval), out + 32);
  sys_put_le32(atomic_get(&idle_latency), out + 36);
  sys_put_le32(atomic_get(&idle_updates), out + 40);
}
struct interval_request {
  struct bt_le_conn_param params;
  int result;
};
static void request_interval(struct bt_conn *conn, void *context) {
  struct interval_request *request = context;
  struct bt_conn_info info;
  request->result = bt_conn_get_info(conn, &info);
  if (request->result)
    return;
  /* A successful update request can merely be queued. Recheck the actual
   * link, including changes subsequently initiated by the central. */
  if (info.le.interval >= request->params.interval_min &&
      info.le.interval <= request->params.interval_max &&
      info.le.latency == request->params.latency &&
      info.le.timeout == request->params.timeout) {
    request->result = -EALREADY;
    return;
  }
  request->result = bt_conn_le_param_update(conn, &request->params);
}
void nape_ble_power_poll(uint16_t latency) {
  static int64_t next_request;
  notify_battery();
  if (!nape_radio_connected()) {
    next_request = 0;
    return;
  }
  int64_t now = k_uptime_get();
  if (now < next_request && atomic_get(&param_latency) == (int)latency)
    return;
  struct interval_request request = {
      .params = {.interval_min = CONFIG_BT_PERIPHERAL_PREF_MIN_INT,
                 .interval_max = CONFIG_BT_PERIPHERAL_PREF_MAX_INT,
                 .latency = latency,
                 .timeout = CONFIG_BT_PERIPHERAL_PREF_TIMEOUT},
      .result = -ENOTCONN,
  };
  atomic_set(&param_latency, latency);
  bt_conn_foreach(BT_CONN_TYPE_LE, request_interval, &request);
  atomic_set(&param_result, request.result);
  next_request = now + 5000;
}
static const struct bt_data ad[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR),
    BT_DATA_BYTES(BT_DATA_UUID16_ALL, 0x12, 0x18, 0x0f, 0x18),
    BT_DATA_BYTES(BT_DATA_GAP_APPEARANCE, 0xc2, 3),
    BT_DATA_BYTES(BT_DATA_PERIPHERAL_INT_RANGE,
                  BT_BYTES_LIST_LE16(CONFIG_BT_PERIPHERAL_PREF_MIN_INT),
                  BT_BYTES_LIST_LE16(CONFIG_BT_PERIPHERAL_PREF_MAX_INT)),
};
static void connected(struct bt_conn *c, uint8_t err) {
  if (err)
    atomic_set(&last_error, err);
  else if ((atomic_get(&requested) || discovery_remaining()) &&
           selected_link(c) &&
           (pairing_remaining() ||
            has_bond(atomic_get(&active_id), bt_conn_get_dst(c)))) {
    atomic_set(&stage, BLE_LINK);
    atomic_set(&last_error, bt_conn_set_security(c, BT_SECURITY_L2));
  } else if (!err)
    bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}
static void disconnected(struct bt_conn *c, uint8_t reason) {
  atomic_clear(&subscribed);
  atomic_clear(&suspended);
  atomic_clear(&last_buttons);
  atomic_clear(&keyboard_subscribed);
  atomic_clear(&consumer_subscribed);
  k_spinlock_key_t key = k_spin_lock(&report_lock);
  memset(keyboard_input.value, 0, keyboard_input.size);
  memset(consumer_input.value, 0, consumer_input.size);
  k_spin_unlock(&report_lock, key);
  k_sem_give(&mode_changed);
}
static void security_changed(struct bt_conn *c, bt_security_t level,
                             enum bt_security_err err) {
  if (err) {
    atomic_set(&last_error, err);
    atomic_set(&stage, BLE_SECURITY_FAILED);
    /* A timed-out SMP channel cannot pair again on this connection. */
    bt_conn_disconnect(c, BT_HCI_ERR_AUTH_FAIL);
  } else if (level >= BT_SECURITY_L2 && !atomic_get(&subscribed)) {
    atomic_clear(&last_error);
    atomic_set(&stage, BLE_ENCRYPTED);
  }
}
BT_CONN_CB_DEFINE(callbacks) = {.connected = connected,
                                .le_param_updated = parameters_updated,
                                .security_changed = security_changed,
                                .disconnected = disconnected};
static void drop(struct bt_conn *c, void *ctx) {
  struct bt_conn_info info;
  if (!bt_conn_get_info(c, &info) &&
      (info.state == BT_CONN_STATE_CONNECTED ||
       info.state == BT_CONN_STATE_DISCONNECTING)) {
    *(bool *)ctx = true;
    if (info.state == BT_CONN_STATE_CONNECTED)
      bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
  }
}
extern const T_ROM_HEADER_FORMAT nonsecure_rom_header;
extern void _isr_wrapper(void);
static int controller_start(void) {
#ifdef NAPE_COMBINED
  if (!nape_radio_claim_ble())
    return -EBUSY;
#endif
  T_ROM_HEADER_FORMAT *header = (void *)STACK_ROM_ADDRESS;
  if (memcmp(header->uuid, nonsecure_rom_header.uuid, UUID_SIZE))
    return -ENODEV;
  atomic_set(&stage, BLE_PHY);
  phy_hw_control_init(false);
  phy_init(false);
  thermal_tracking_timer_init();
  atomic_set(&stage, BLE_ROM);
  ((BOOL_PATCH_FUNC)header->entry_ptr)();
  RamVectorTableUpdate(BTMAC_VECTORn, (IRQ_Fun)_isr_wrapper);
  RamVectorTableUpdate(BTMAC_WRAP_AROUND_VECTORn, (IRQ_Fun)_isr_wrapper);
  atomic_set(&stage, BLE_HOST);
  int rc = bt_enable(NULL);
  if (!rc)
    rc = settings_load_subtree("bt");
  if (!rc)
    rc = settings_load_subtree_direct("nape/ble_slot", load_slot, NULL);
  if (!rc)
    rc = bt_conn_auth_cb_register(&pairing_auth);
  if (!rc)
    rc = bt_conn_auth_info_cb_register(&pairing_info);
  if (!rc)
    rc = nape_power_init();
  return rc;
}
static void radio_worker(void *a, void *b, void *c) {
  bool initialized = false, enabled = false;
  int command = 0;
  for (;;) {
    int32_t remaining = discovery_remaining();
    bool want =
        (atomic_get(&requested) && !atomic_get(&overnight)) || remaining;
    if (want && !initialized) {
      int rc = controller_start();
      if (rc) {
        atomic_set(&last_error, rc);
        return;
      }
      initialized = true;
    }
    int next = atomic_set(&slot_command, 0);
    if (next)
      command = next;
    bool expired = atomic_get(&pair_until) && !pairing_remaining();
    if (want && command == selection.slot && !atomic_get(&pair_until)) {
      command = 0;
    }
    if (!want || command || expired) {
      if (enabled || atomic_get(&pair_until)) {
        atomic_set(&active_id, -1);
        atomic_clear(&pair_until);
        indicator_ble_pairing_end();
        bt_le_adv_stop();
        enabled = false;
      }
      bool dropping = false;
      if (initialized)
        bt_conn_foreach(BT_CONN_TYPE_LE, drop, &dropping);
      if (dropping) {
        k_sem_take(&mode_changed, K_MSEC(50));
        continue;
      }
      if (command && want) {
        unsigned slot = command & 3;
        bool pair = (command & 4) != 0;
        int rc = select_slot(slot, pair);
        if (rc)
          atomic_set(&last_error, rc);
        else {
          if (pair) {
            atomic_set(&pair_until, k_uptime_get_32() + 60000u);
            indicator_ble_slot(slot, true);
          }
        }
      }
      command = 0;
    }
    int id = slot_identity();
    if (want && !enabled && (pairing_remaining() || has_bond(id, NULL))) {
      static const char *const names[] = {"Nape Pro BLE", "Nape Pro BLE 1",
                                          "Nape Pro BLE 2", "Nape Pro BLE 3"};
      const struct bt_data scan_name =
          BT_DATA(BT_DATA_NAME_COMPLETE, names[id], strlen(names[id]));
      struct bt_le_adv_param params = *BT_LE_ADV_CONN;
      /* Keep the advertised slot address stable across this upgrade. */
      params.options |= BT_LE_ADV_OPT_USE_IDENTITY;
      params.id = id;
      atomic_set(&active_id, id);
      atomic_set(&stage, BLE_ADVERTISE);
      int rc = bt_le_adv_start(&params, ad, ARRAY_SIZE(ad), &scan_name, 1);
      atomic_set(&last_error, rc);
      enabled = !rc;
      if (rc) {
        k_sem_take(&mode_changed, K_MSEC(250));
        continue;
      }
    }
    int32_t pairing = pairing_remaining();
    if (pairing && (!remaining || pairing < remaining))
      remaining = pairing;
    k_sem_take(&mode_changed, remaining ? K_MSEC(remaining) : K_FOREVER);
  }
}
K_THREAD_DEFINE(ble_worker, 2048, radio_worker, NULL, NULL, NULL, 7, 0, 0);
bool nape_radio_start(const uint8_t unused[12]) {
  atomic_set(&requested, 1);
  k_sem_give(&mode_changed);
  return true;
}
void nape_radio_stop(void) {
  atomic_clear(&requested);
  atomic_clear(&discovery_until);
  k_sem_give(&mode_changed);
}
bool nape_radio_connected(void) {
  return atomic_get(&requested) && !atomic_get(&overnight) &&
         atomic_get(&subscribed) && !atomic_get(&suspended);
}
static bool send_key_input(unsigned index, struct key_input *report,
                           const uint8_t *data) {
  if (!atomic_get(&requested) || atomic_get(&overnight) ||
      atomic_get(&suspended))
    return false;
  if (bt_gatt_notify(NULL, &hid_service.attrs[index], data, report->size))
    return false;
  k_spinlock_key_t key = k_spin_lock(&report_lock);
  memcpy(report->value, data, report->size);
  k_spin_unlock(&report_lock, key);
  return true;
}
bool nape_ble_keyboard(const uint8_t report[8]) {
  return atomic_get(&keyboard_subscribed) &&
         send_key_input(KEYBOARD_VALUE, &keyboard_input, report);
}
bool nape_ble_consumer(uint8_t buttons) {
  return atomic_get(&consumer_subscribed) &&
         send_key_input(CONSUMER_VALUE, &consumer_input, &buttons);
}
bool nape_radio_mouse(uint8_t buttons, int16_t x, int16_t y, int8_t wheel,
                      int8_t pan) {
  if (!nape_radio_connected())
    return false;
  uint8_t data[7] = {buttons, 0, 0, 0, 0, wheel, pan};
  sys_put_le16(x, data + 1);
  sys_put_le16(y, data + 3);
  if (bt_gatt_notify(NULL, &hid_service.attrs[MOUSE_VALUE], data, sizeof(data)))
    return false;
  atomic_set(&last_buttons, buttons);
  return true;
}
