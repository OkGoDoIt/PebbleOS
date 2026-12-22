/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

//! What the watch actually hands to DLS, byte for byte.
//!
//! Trap 1's four existing checks (analytics.def parity, the Python schema guard, the compile-time
//! asserts, the ELF layout dump) all describe the record's SHAPE. None of them looks at a record
//! the firmware built, and none of them looks at delivery at all -- so a heartbeat that carries
//! zeros, or one that silently stops being logged, passes every one of them. That gap is why the
//! official app's Battery screen has now been the first thing to notice four separate faults.
//!
//! These tests drive the real backend: set metrics through the published ops, run the heartbeat,
//! and read the bytes back out of a fake dls_log() at the offsets the backend decodes.

#include "fake_rtc.h"
#include "fake_sys_work.h"
#include "fake_work.h"
#include "pbl/analytics/analytics.h"
#include "pbl/analytics/native_heartbeat_stats.h"
#include "pbl/kernel/heap.h"
#include "pbl/util/build_id.h"
#include "pebble/services/data_logging/data_logging_service.h"
#include "stubs_logging.h"

#include <stdint.h>
#include <string.h>

#include <pbl_test.h>

// The offsets the official backend reads for a version-3 record. Deliberately spelled out again
// rather than taken from the DLS backend: a test that derives its expectations from the code under
// test proves only that the code agrees with itself.
#define WIRE_SIZE_V3              563
#define OFF_VERSION               0
#define OFF_BATTERY_SOC_PCT       102
#define OFF_BATTERY_SOC_PCT_SCALE 106
#define OFF_BATTERY_TTE_S         126
#define OFF_WATCHFACE_NAME        330
#define OFF_BATTERY_SOC_PCT_MIN   557

extern void pbl_analytics__dls_test_reset(void);

static void prv_collect(void) {
}
PBL_ANALYTICS_COLLECTOR_DEFINE(prv_collect);

size_t pbl_heap_min_headroom(const struct pbl_heap *heap) {
  return 0;
}

void pbl_heap_reset_high_water_mark(struct pbl_heap *heap) {
}

void pbl_heap_stats(struct pbl_heap *heap, unsigned int *used, unsigned int *free,
                    unsigned int *max_free) {
  *used = 0;
  *free = 0;
  *max_free = 0;
}

static void prv_heartbeat(void) {
  fake_work_fire(fake_work_get_next());
  fake_sys_work_callbacks_invoke_pending();
}

const ElfExternalNote TINTIN_BUILD_ID = {
  .name_length = 4,
  .data_length = BUILD_ID_EXPECTED_LEN,
  .type = 3,
  .data =
      "GNU\0"
      "0123456789abcdefghij",
};

// ---- fake DLS ----

static DataLoggingSession *s_fake_session;
static uint16_t s_created_item_size;
static bool s_created_buffered;
static uint32_t s_create_count;
static bool s_create_fails;
static DataLoggingResult s_log_result;
static uint8_t s_last_payload[WIRE_SIZE_V3 * 2];
static uint32_t s_last_payload_len;
static uint32_t s_log_count;

DataLoggingSession *dls_create(uint32_t tag, DataLoggingItemType item_type, uint16_t item_size,
                               bool buffered, bool resume, const Uuid *uuid) {
  s_create_count++;
  s_created_item_size = item_size;
  s_created_buffered = buffered;
  if (s_create_fails) {
    return NULL;
  }
  // DataLoggingSession is opaque; the DLS backend only ever passes the handle back to us.
  static uint8_t s_session_storage;
  s_fake_session = (DataLoggingSession *)&s_session_storage;
  return s_fake_session;
}

DataLoggingResult dls_log(DataLoggingSession *session, const void *data, uint32_t num_items) {
  s_log_count++;
  if (s_log_result == DATA_LOGGING_SUCCESS) {
    // The item size the session was created with is what the phone slices the payload by, so that
    // is exactly how many bytes leave the watch per record.
    s_last_payload_len = s_created_item_size * num_items;
    pbl_test_assert(s_last_payload_len <= sizeof(s_last_payload));
    memcpy(s_last_payload, data, s_last_payload_len);
  }
  return s_log_result;
}

// ---- helpers ----

static uint32_t prv_u32_at(size_t offset) {
  uint32_t value;
  memcpy(&value, &s_last_payload[offset], sizeof(value));
  return value;
}

static uint16_t prv_u16_at(size_t offset) {
  uint16_t value;
  memcpy(&value, &s_last_payload[offset], sizeof(value));
  return value;
}

static void prv_set_unsigned(enum pbl_analytics_key key, uint32_t value) {
  sys_pbl_analytics_set_unsigned(key, value);
}

PBL_TEST_SETUP(analytics_native_heartbeat) {
  s_fake_session = NULL;
  s_created_item_size = 0;
  s_created_buffered = true;
  s_create_count = 0;
  s_create_fails = false;
  s_log_result = DATA_LOGGING_SUCCESS;
  s_last_payload_len = 0;
  s_log_count = 0;
  memset(s_last_payload, 0, sizeof(s_last_payload));
  fake_rtc_init(0, 1000);
  fake_work_cleanup();
  fake_sys_work_callbacks_cleanup();
  pbl_analytics__dls_test_reset();
  pbl_analytics_init();
  fake_sys_work_callbacks_invoke_pending();
}

PBL_TEST_TEARDOWN(analytics_native_heartbeat) {
}

//! The session must be created unbuffered and at the version-3 wire size. A buffered session caps
//! items at 300 bytes and would refuse the record outright.
PBL_TEST(analytics_native_heartbeat, session_is_unbuffered_at_the_v3_wire_size) {
  prv_heartbeat();

  pbl_test_assert_eq(s_create_count, 1);
  pbl_test_assert_eq(s_created_item_size, WIRE_SIZE_V3);
  pbl_test_assert(!s_created_buffered);
  pbl_test_assert_eq(s_last_payload_len, WIRE_SIZE_V3);
}

//! The whole point of the record: the values the collectors set must land where the backend reads
//! them. A heartbeat full of zeros is what "0% battery, Empty in: --" looks like in the cloud, and
//! nothing else in the tree would notice it.
PBL_TEST(analytics_native_heartbeat, carries_the_values_the_collectors_set) {
  prv_set_unsigned(PBL_ANALYTICS_KEY(battery_soc_pct), 7400);
  prv_set_unsigned(PBL_ANALYTICS_KEY(battery_soc_pct_min), 7100);
  prv_set_unsigned(PBL_ANALYTICS_KEY(battery_tte_s), 86400);
  sys_pbl_analytics_set_string(PBL_ANALYTICS_KEY(watchface_name), "MonthGrid");

  prv_heartbeat();

  pbl_test_assert_eq(s_last_payload[OFF_VERSION], 3);
  pbl_test_assert_eq(prv_u32_at(OFF_BATTERY_SOC_PCT), 7400);
  pbl_test_assert_eq(prv_u16_at(OFF_BATTERY_SOC_PCT_SCALE), 100);
  pbl_test_assert_eq(prv_u32_at(OFF_BATTERY_TTE_S), 86400);
  pbl_test_assert_eq(prv_u32_at(OFF_BATTERY_SOC_PCT_MIN), 7100);
  pbl_test_assert_str_eq((const char *)&s_last_payload[OFF_WATCHFACE_NAME], "MonthGrid");
}

//! Scaled metrics are only meaningful with their scale, and the backend divides by it. A zero
//! scale would read as 0% however healthy the battery is.
PBL_TEST(analytics_native_heartbeat, scale_is_never_zero) {
  prv_heartbeat();

  pbl_test_assert(prv_u16_at(OFF_BATTERY_SOC_PCT_SCALE) != 0);
}

//! A failed log must not end heartbeat reporting for the rest of the boot. DATA_LOGGING_CLOSED
//! means the session is gone for good and nothing else recreates it, so the cached handle has to
//! be dropped or every later heartbeat fails against a dead session in silence.
PBL_TEST(analytics_native_heartbeat, recovers_from_a_failed_log) {
  prv_heartbeat();
  pbl_test_assert_eq(s_create_count, 1);

  s_log_result = DATA_LOGGING_CLOSED;
  prv_heartbeat();
  pbl_test_assert_eq(s_create_count, 1);

  s_log_result = DATA_LOGGING_SUCCESS;
  prv_set_unsigned(PBL_ANALYTICS_KEY(battery_soc_pct), 6600);
  prv_heartbeat();

  pbl_test_assert_eq(s_create_count, 2);
  pbl_test_assert_eq(prv_u32_at(OFF_BATTERY_SOC_PCT), 6600);
}

//! A session that cannot be created costs one heartbeat, not a reboot loop: the hourly heartbeat
//! would otherwise become an hourly assert.
PBL_TEST(analytics_native_heartbeat, survives_a_failed_create) {
  s_create_fails = true;
  prv_heartbeat();
  pbl_test_assert_eq(s_log_count, 0);

  s_create_fails = false;
  prv_heartbeat();
  pbl_test_assert_eq(s_log_count, 1);
}

//! The counters behind Settings > Audio Companion > Diagnostics. They are the only way to tell,
//! from the watch, whether a Battery-screen fault is upstream or downstream of the record.
PBL_TEST(analytics_native_heartbeat, accounts_for_what_it_emitted) {
  NativeHeartbeatStats stats;

  pbl_analytics_native_get_heartbeat_stats(&stats);
  pbl_test_assert_eq(stats.attempts, 0);
  pbl_test_assert_eq(stats.last_result, NATIVE_HEARTBEAT_RESULT_NONE);

  prv_set_unsigned(PBL_ANALYTICS_KEY(battery_soc_pct), 7400);
  prv_heartbeat();

  pbl_analytics_native_get_heartbeat_stats(&stats);
  pbl_test_assert_eq(stats.attempts, 1);
  pbl_test_assert_eq(stats.logged, 1);
  pbl_test_assert_eq(stats.failures, 0);
  pbl_test_assert_eq(stats.last_battery_soc_pct, 74);

  s_log_result = DATA_LOGGING_BUSY;
  prv_heartbeat();

  pbl_analytics_native_get_heartbeat_stats(&stats);
  pbl_test_assert_eq(stats.attempts, 2);
  pbl_test_assert_eq(stats.logged, 1);
  pbl_test_assert_eq(stats.failures, 1);
  pbl_test_assert_eq(stats.last_result, DATA_LOGGING_BUSY);
}

//! Storage resets each period, so a metric nobody re-collected reads as zero. That is the shape of
//! a "0% battery" record, and it is worth pinning: it means the value must be collected on every
//! heartbeat, not merely once.
PBL_TEST(analytics_native_heartbeat, period_storage_resets_between_heartbeats) {
  prv_set_unsigned(PBL_ANALYTICS_KEY(battery_soc_pct), 7400);
  prv_heartbeat();
  pbl_test_assert_eq(prv_u32_at(OFF_BATTERY_SOC_PCT), 7400);

  prv_heartbeat();
  pbl_test_assert_eq(prv_u32_at(OFF_BATTERY_SOC_PCT), 0);
}
