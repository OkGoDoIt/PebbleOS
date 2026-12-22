/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "service_changed.h"

#include <pbl/logging/logging.h>

#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <nimble/nimble_port.h>
#include <pebble/system/reboot_reason.h>
#include <services/gatt/ble_svc_gatt.h>

PBL_LOG_MODULE_DECLARE(service_bluetooth, CONFIG_SERVICE_BLUETOOTH_LOG_LEVEL);

#define INDICATION_DELAY_MS 10000U
#define MAX_ATTEMPTS        5U

/* Only the ordinary advertiser calls us, on the host task. */
static struct ble_npl_callout s_callout;
static bool s_initialized;
static bool s_attempted;
static uint8_t s_attempts;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_value_handle;

static void prv_indicate(struct ble_npl_event *event) {
  if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
    return;
  }

  /* Invalidate the peer's entire attribute cache. NimBLE consumes the mbuf. */
  const uint8_t range[] = {0x01, 0x00, 0xff, 0xff};
  struct os_mbuf *om = ble_hs_mbuf_from_flat(range, sizeof(range));
  if (om != nullptr) {
    const int rc = ble_gatts_indicate_custom(s_conn_handle, s_value_handle, om);
    if (rc != 0) {
      PBL_LOG_DBG("Service Changed indication failed: %d", rc);
    }
  }
}

void bt_service_changed_gap_event(const struct ble_gap_event *event) {
  if (event->type == BLE_GAP_EVENT_DISCONNECT) {
    if (s_initialized) {
      ble_npl_callout_stop(&s_callout);
    }
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_attempted = false;
    return;
  }

  if (event->type != BLE_GAP_EVENT_SUBSCRIBE) {
    return;
  }
#ifndef CONFIG_SHELL_RECOVERY
  if (reboot_reason_get_last_reboot_reason() != RebootReasonCode_SoftwareUpdate) {
    return;
  }
#endif

  const ble_uuid16_t service = BLE_UUID16_INIT(0x1801);
  const ble_uuid16_t characteristic = BLE_UUID16_INIT(BLE_SVC_GATT_CHR_SERVICE_CHANGED_UUID16);
  uint16_t handle;
  if (ble_gatts_find_chr(&service.u, &characteristic.u, nullptr, &handle) != 0 ||
      event->subscribe.attr_handle != handle) {
    return;
  }

  if (!event->subscribe.cur_indicate) {
    if (s_initialized && s_conn_handle == event->subscribe.conn_handle) {
      ble_npl_callout_stop(&s_callout);
      s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    }
    return;
  }
  if (s_attempted) {
    return;
  }
#ifndef CONFIG_SHELL_RECOVERY
  if (s_attempts >= MAX_ATTEMPTS) {
    return;
  }
#endif

  if (!s_initialized) {
    ble_npl_callout_init(&s_callout, nimble_port_get_dflt_eventq(), prv_indicate, nullptr);
    s_initialized = true;
  }
  s_conn_handle = event->subscribe.conn_handle;
  s_value_handle = handle;
  /* Sending during iOS's initial discovery can make it lose the GAP service. */
  if (ble_npl_callout_reset(&s_callout, ble_npl_time_ms_to_ticks32(INDICATION_DELAY_MS)) == 0) {
    s_attempted = true;
    ++s_attempts;
  }
}
