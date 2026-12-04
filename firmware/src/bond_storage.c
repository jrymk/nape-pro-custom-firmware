/* Serialize the Bluetooth settings backend with the stock-data restore.
 * NVS is used exclusively by Bluetooth. Its reads do not modify flash. */
#include "report_transport.h"
#include "service.h"
#include <zephyr/fs/nvs.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/flash_map.h>

BUILD_ASSERT(FIXED_PARTITION_OFFSET(ble_settings) == USER_BASE + 7 * SECTOR);
BUILD_ASSERT(FIXED_PARTITION_SIZE(ble_settings) == 3 * SECTOR);
BUILD_ASSERT(IS_ENABLED(CONFIG_SETTINGS_NVS),
             "Bluetooth requires persistent settings");

static K_MUTEX_DEFINE(storage_lock);
static bool allowed;

void nape_ble_bond_storage(bool writable) {
  k_mutex_lock(&storage_lock, K_FOREVER);
  allowed = writable;
  k_mutex_unlock(&storage_lock);
}

int __real_nvs_mount(struct nvs_fs *fs);
ssize_t __real_nvs_write(struct nvs_fs *fs, uint16_t id, const void *data,
                         size_t len);

int __wrap_nvs_mount(struct nvs_fs *fs) {
  k_mutex_lock(&storage_lock, K_FOREVER);
  int rc = allowed ? __real_nvs_mount(fs) : -EROFS;
  k_mutex_unlock(&storage_lock);
  return rc;
}

ssize_t __wrap_nvs_write(struct nvs_fs *fs, uint16_t id, const void *data,
                         size_t len) {
  k_mutex_lock(&storage_lock, K_FOREVER);
  ssize_t rc = allowed ? __real_nvs_write(fs, id, data, len) : -EROFS;
  k_mutex_unlock(&storage_lock);
  return rc;
}

int __wrap_nvs_delete(struct nvs_fs *fs, uint16_t id) {
  return __wrap_nvs_write(fs, id, NULL, 0);
}
