/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>

#include <pbl/analytics/heartbeat.h>
#include <pbl/analytics/native_heartbeat_stats.h>
#include <pbl/analytics/storage.h>
#include <pbl/kernel/mutex.h>
#include <pbl/kernel/time.h>
#include <pbl/util/uuid.h>

#include <pebble/services/data_logging/data_logging_service.h>

static DataLoggingSession *s_session;
static PBL_MUTEX_DEFINE(s_stats_lock);
static NativeHeartbeatStats s_stats = {.last_result = NATIVE_HEARTBEAT_RESULT_NONE};

static int prv_store(const void *record, size_t len) {
  const struct native_heartbeat_record *heartbeat = record;
  int8_t result = NATIVE_HEARTBEAT_RESULT_NO_SESSION;

  if (s_session == nullptr) {
    const Uuid system_uuid = UUID_SYSTEM;
    /* Use the v3 wire prefix. Buffered DLS cannot hold a record this size. */
    s_session = dls_create(DlsSystemTagAnalyticsNativeHeartbeat, DATA_LOGGING_BYTE_ARRAY,
                           NATIVE_HEARTBEAT_TRANSMIT_SIZE, false, false, &system_uuid);
  }
  if (s_session != nullptr) {
    result = (int8_t)dls_log(s_session, record, 1);
    if (result != DATA_LOGGING_SUCCESS) {
      s_session = nullptr;
    }
  }

  pbl_mutex_lock(&s_stats_lock, PBL_FOREVER);
  s_stats.attempts++;
  s_stats.last_result = result;
  s_stats.last_battery_soc_pct =
      (uint8_t)(heartbeat->metric_battery_soc_pct / heartbeat->metric_battery_soc_pct_scale);
  if (result == DATA_LOGGING_SUCCESS) {
    s_stats.logged++;
    s_stats.last_logged_uptime_s = (uint32_t)(pbl_uptime_ms() / 1000U);
  } else {
    s_stats.failures++;
  }
  pbl_mutex_unlock(&s_stats_lock);

  if (result == NATIVE_HEARTBEAT_RESULT_NO_SESSION) {
    return -ENOMEM;
  }
  return result == DATA_LOGGING_SUCCESS ? 0 : -EIO;
}

PBL_ANALYTICS_STORAGE_DEFINE(data_logging, nullptr, prv_store);

void pbl_analytics_native_get_heartbeat_stats(NativeHeartbeatStats *stats_out) {
  pbl_mutex_lock(&s_stats_lock, PBL_FOREVER);
  *stats_out = s_stats;
  pbl_mutex_unlock(&s_stats_lock);
}

#if UNITTEST
void pbl_analytics__dls_test_reset(void) {
  s_session = nullptr;
  s_stats = (NativeHeartbeatStats){.last_result = NATIVE_HEARTBEAT_RESULT_NONE};
}
#endif
