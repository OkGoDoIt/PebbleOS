/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <inttypes.h>
#include <string.h>

#include <pbl/drivers/bt_hci/sf32lb.h>
#include <pbl/kernel/time.h>
#include <pbl/logging/logging.h>
#include <pbl/settings/settings.h>
#include <pbl/wire/wire.h>

#include <pebble/services/bluetooth/lcpu_stalls.h>
#include <pebble/services/bluetooth/link.h>

PBL_LOG_MODULE_DECLARE(service_bluetooth, CONFIG_SERVICE_BLUETOOTH_LOG_LEVEL);

#define FILE_NAME "/lcpustalls"
#define FILE_SIZE 256

// The flash log keeps hours, and a stall may take weeks to come: a lasting count is what tells
// whether they happen. Stored as it is, so fields are only added with another key.
struct record {
  struct pbl_bt_hci_sf32lb_stalls stalls;
  // UTC seconds it was stored at, up to a minute after the change
  uint32_t last;
};

static const char s_key[] = "stalls";

// Up to this boot
static struct pbl_bt_hci_sf32lb_stalls s_before;
static uint32_t s_last;

static void prv_total(struct pbl_bt_hci_sf32lb_stalls *total) {
  pbl_bt_hci_sf32lb_get_stalls(BT_HCI, total);
  total->stalls += s_before.stalls;
  total->taken += s_before.taken;
  total->empty += s_before.empty;
  total->recovered += s_before.recovered;
  total->rings += s_before.rings;
}

static void prv_log(void) {
  struct pbl_bt_hci_sf32lb_stalls total;

  prv_total(&total);
  PBL_LOG_INFO("LCPU stalls ever: %" PRIu32 " (%" PRIu32 " taken, %" PRIu32 " empty), %" PRIu32
               " recovered, %" PRIu32 " rings, stored at %" PRIu32,
               total.stalls, total.taken, total.empty, total.recovered, total.rings, s_last);
}

// On the system work queue, seldom
static void prv_changed(void) {
  struct pbl_settings_file file;
  struct record record;
  int ret;

  s_last = (uint32_t)pbl_realtime();
  prv_total(&record.stalls);
  record.last = s_last;

  ret = pbl_settings_open(&file, FILE_NAME, FILE_SIZE);
  if (ret == 0) {
    ret = pbl_settings_set(&file, s_key, strlen(s_key), &record, sizeof(record));
    pbl_settings_close(&file);
  }
  if (ret != 0) {
    PBL_LOG_ERR("Failed to store the LCPU stalls (%d)", ret);
  }
}

static void prv_connection_changed(void *data, void *context) {
  if ((bool)(uintptr_t)data) {
    prv_log();
  }
}

static struct pbl_wire_subscriber s_connection_subscriber = {
  .chan = &bt_connection_chan,
  .fn = prv_connection_changed,
};

void bt_lcpu_stalls_init(void) {
  struct pbl_settings_file file;
  struct record record;

  s_before = (struct pbl_bt_hci_sf32lb_stalls){0};
  s_last = 0U;

  if (pbl_settings_open(&file, FILE_NAME, FILE_SIZE) == 0) {
    if (pbl_settings_get_len(&file, s_key, strlen(s_key)) == sizeof(record) &&
        pbl_settings_get(&file, s_key, strlen(s_key), &record, sizeof(record)) == 0) {
      s_before = record.stalls;
      s_last = record.last;
    }
    pbl_settings_close(&file);
  }

  prv_log();
  pbl_wire_subscribe(&s_connection_subscriber);
  pbl_bt_hci_sf32lb_set_stall_cb(BT_HCI, prv_changed);
}
