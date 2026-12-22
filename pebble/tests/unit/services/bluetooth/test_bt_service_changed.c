/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "services/bluetooth/service_changed.h"

#include <host/ble_hs.h>
#include <nimble/nimble_port.h>
#include <pbl_test.h>
#include <pebble/system/reboot_reason.h>

#define VALUE_HANDLE 0x0a
#define PHONE_HANDLE 3U

static RebootReasonCode s_reason;
static ble_npl_event_fn *s_callback;
static bool s_pending;
static unsigned s_indications;
static struct os_mbuf s_mbuf;

RebootReasonCode reboot_reason_get_last_reboot_reason(void) {
  return s_reason;
}

struct ble_npl_eventq *nimble_port_get_dflt_eventq(void) {
  return nullptr;
}

void npl_pbl_callout_init(struct ble_npl_callout *co, struct ble_npl_eventq *evq,
                          ble_npl_event_fn *cb, void *arg) {
  s_callback = cb;
}

ble_npl_error_t npl_pbl_callout_reset(struct ble_npl_callout *co, ble_npl_time_t ticks) {
  pbl_test_assert_eq(ticks, pbl_ms_to_ticks(10000U));
  s_pending = true;
  return 0;
}

void npl_pbl_callout_stop(struct ble_npl_callout *co) {
  s_pending = false;
}

int ble_gatts_find_chr(const ble_uuid_t *svc, const ble_uuid_t *chr, uint16_t *def, uint16_t *val) {
  pbl_test_assert_eq(BLE_UUID16(svc)->value, 0x1801);
  pbl_test_assert_eq(BLE_UUID16(chr)->value, 0x2a05);
  *val = VALUE_HANDLE;
  return 0;
}

struct os_mbuf *ble_hs_mbuf_from_flat(const void *data, uint16_t len) {
  const uint8_t full_range[] = {1, 0, 0xff, 0xff};
  pbl_test_assert_eq(len, sizeof(full_range));
  pbl_test_assert_mem_eq(data, full_range, sizeof(full_range));
  return &s_mbuf;
}

int ble_gatts_indicate_custom(uint16_t conn, uint16_t attr, struct os_mbuf *om) {
  pbl_test_assert_eq(conn, PHONE_HANDLE);
  pbl_test_assert_eq(attr, VALUE_HANDLE);
  pbl_test_assert(om == &s_mbuf);
  s_indications++;
  return 0;
}

PBL_TEST(bt_service_changed, restored_cccd_invalidates_once_after_upgrade) {
  const struct ble_gap_event restore = {
    .type = BLE_GAP_EVENT_SUBSCRIBE,
    .subscribe = {
      .conn_handle = PHONE_HANDLE,
      .attr_handle = VALUE_HANDLE,
      .reason = BLE_GAP_SUBSCRIBE_REASON_RESTORE,
      .cur_indicate = true,
    },
  };
  const struct ble_gap_event disconnect = {
    .type = BLE_GAP_EVENT_DISCONNECT,
    .disconnect.conn.conn_handle = PHONE_HANDLE,
  };

  bt_service_changed_gap_event(&restore);
  pbl_test_assert(!s_pending);

  s_reason = RebootReasonCode_SoftwareUpdate;
  bt_service_changed_gap_event(&restore);
  pbl_test_assert(s_pending);
  bt_service_changed_gap_event(&disconnect);
  pbl_test_assert(!s_pending);
  s_callback(nullptr);
  pbl_test_assert_eq(s_indications, 0);

  bt_service_changed_gap_event(&restore);
  pbl_test_assert(s_pending);
  s_pending = false;
  s_callback(nullptr);
  pbl_test_assert_eq(s_indications, 1);

  bt_service_changed_gap_event(&restore);
  pbl_test_assert(!s_pending);
}
