/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <pbl/kernel/compiler.h>
#include <pbl/util/build_id.h>

#define NATIVE_HEARTBEAT_RECORD_VERSION 3

/* Wire size the official backend decodes for each record version. The version byte at offset 0 is
 * the only thing it keys the layout off, so a layout change must come with a version bump. */
#define NATIVE_HEARTBEAT_WIRE_SIZE_V1 527
#define NATIVE_HEARTBEAT_WIRE_SIZE_V2 523
#define NATIVE_HEARTBEAT_WIRE_SIZE_V3 563

/* sizeof() the struct upstream declares; grows whenever upstream appends a metric (v4.33:
 * touch_gated_touchdown_count; v4.40: display_update_count, display_flush_time_ms,
 * touch_driver_awake_time_ms; v4.47: ram_used_ms, which upstream inserted mid-record and we
 * append), each time without bumping the version byte. */
#define NATIVE_HEARTBEAT_RECORD_WIRE_SIZE 583

/* What we put on the wire: the prefix the emitted version byte promises. Sending the whole struct
 * makes the watch advertise version 3 while emitting extra bytes; the backend slices batches at
 * 563, so every record after the first decodes shifted: battery_soc_pct reads a zero metric and
 * watchface_name turns to mojibake. Transmit the version-3 prefix until the backend decodes a
 * newer version. */
#define NATIVE_HEARTBEAT_TRANSMIT_SIZE NATIVE_HEARTBEAT_WIRE_SIZE_V3

/* Heartbeat record, packed */
struct PBL_PACKED native_heartbeat_record {
  uint8_t version;
  uint64_t timestamp;
  uint8_t build_id[BUILD_ID_EXPECTED_LEN];
#define PBL_ANALYTICS_METRIC_DEFINE_UNSIGNED(key) uint32_t metric_##key;
#define PBL_ANALYTICS_METRIC_DEFINE_SIGNED(key)   int32_t metric_##key;
#define PBL_ANALYTICS_METRIC_DEFINE_SCALED_UNSIGNED(key, scale) \
  uint32_t metric_##key;                                        \
  uint16_t metric_##key##_scale;
#define PBL_ANALYTICS_METRIC_DEFINE_SCALED_SIGNED(key, scale) \
  int32_t metric_##key;                                       \
  uint16_t metric_##key##_scale;
#define PBL_ANALYTICS_METRIC_DEFINE_TIMER(key)       uint32_t metric_##key;
#define PBL_ANALYTICS_METRIC_DEFINE_STRING(key, len) char metric_##key[(len) + 1];
#include <pbl/analytics/analytics.def>
#undef PBL_ANALYTICS_METRIC_DEFINE_UNSIGNED
#undef PBL_ANALYTICS_METRIC_DEFINE_SIGNED
#undef PBL_ANALYTICS_METRIC_DEFINE_SCALED_UNSIGNED
#undef PBL_ANALYTICS_METRIC_DEFINE_SCALED_SIGNED
#undef PBL_ANALYTICS_METRIC_DEFINE_TIMER
#undef PBL_ANALYTICS_METRIC_DEFINE_STRING
};

/* The record is logged as a raw byte blob, so it must have no padding. */
static_assert(sizeof(struct native_heartbeat_record) ==
                  sizeof(uint8_t) + sizeof(uint64_t) + BUILD_ID_EXPECTED_LEN
#define PBL_ANALYTICS_METRIC_DEFINE_UNSIGNED(key)               +sizeof(uint32_t)
#define PBL_ANALYTICS_METRIC_DEFINE_SIGNED(key)                 +sizeof(int32_t)
#define PBL_ANALYTICS_METRIC_DEFINE_SCALED_UNSIGNED(key, scale) +sizeof(uint32_t) + sizeof(uint16_t)
#define PBL_ANALYTICS_METRIC_DEFINE_SCALED_SIGNED(key, scale)   +sizeof(int32_t) + sizeof(uint16_t)
#define PBL_ANALYTICS_METRIC_DEFINE_TIMER(key)                  +sizeof(uint32_t)
#define PBL_ANALYTICS_METRIC_DEFINE_STRING(key, len)            +((len) + 1)
#include <pbl/analytics/analytics.def>
#undef PBL_ANALYTICS_METRIC_DEFINE_UNSIGNED
#undef PBL_ANALYTICS_METRIC_DEFINE_SIGNED
#undef PBL_ANALYTICS_METRIC_DEFINE_SCALED_UNSIGNED
#undef PBL_ANALYTICS_METRIC_DEFINE_SCALED_SIGNED
#undef PBL_ANALYTICS_METRIC_DEFINE_TIMER
#undef PBL_ANALYTICS_METRIC_DEFINE_STRING
              ,
              "native_heartbeat_record must be packed (no padding)");

static_assert(sizeof(struct native_heartbeat_record) == NATIVE_HEARTBEAT_RECORD_WIRE_SIZE,
              "native_heartbeat_record wire size changed");
static_assert(offsetof(struct native_heartbeat_record, version) == 0,
              "native_heartbeat_record version offset changed");
static_assert(offsetof(struct native_heartbeat_record, timestamp) == 1,
              "native_heartbeat_record timestamp offset changed");
static_assert(offsetof(struct native_heartbeat_record, build_id) == 9,
              "native_heartbeat_record build_id offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_battery_soc_pct) == 102,
              "native_heartbeat_record battery_soc_pct offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_battery_soc_pct_scale) == 106,
              "native_heartbeat_record battery_soc_pct scale offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_battery_soc_pct_drop) == 108,
              "native_heartbeat_record battery_soc_pct_drop offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_battery_voltage) == 114,
              "native_heartbeat_record battery_voltage offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_battery_tte_s) == 126,
              "native_heartbeat_record battery_tte_s offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_watchface_time_ms) == 326,
              "native_heartbeat_record watchface_time_ms offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_watchface_name) == 330,
              "native_heartbeat_record watchface_name offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_watchface_uuid) == 363,
              "native_heartbeat_record watchface_uuid offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_ppog_reversed) == 467,
              "native_heartbeat_record ppog_reversed offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_settings_touch_enabled) == 499,
              "native_heartbeat_record settings_touch_enabled offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_connectivity_expected_time_ms) == 519,
              "native_heartbeat_record connectivity_expected_time_ms offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_battery_soc_pct_min) == 557,
              "native_heartbeat_record battery_soc_pct_min offset changed");
static_assert(offsetof(struct native_heartbeat_record, metric_touch_gated_touchdown_count) == 563,
              "native_heartbeat_record first untransmitted metric offset changed");

/* Transmitted size and version byte must move together; the backend has no other layout selector.
 * If an upstream merge trips these, do not just update the numbers: confirm what the official
 * backend decodes for the new version first. Getting this wrong reports 0% battery and a garbled
 * watchface name on the official Battery screen, with no error anywhere. */
static_assert(NATIVE_HEARTBEAT_RECORD_VERSION == 3,
              "heartbeat version byte changed: add its backend wire size, then point "
              "NATIVE_HEARTBEAT_TRANSMIT_SIZE at it only once the backend decodes that version");
static_assert(NATIVE_HEARTBEAT_TRANSMIT_SIZE == NATIVE_HEARTBEAT_WIRE_SIZE_V3,
              "transmitted heartbeat size must match the layout its version byte promises");
static_assert(NATIVE_HEARTBEAT_TRANSMIT_SIZE <= sizeof(struct native_heartbeat_record),
              "transmitted heartbeat size must not exceed the record");
/* Only metrics appended after version 3 was defined may fall outside the transmitted prefix, so
 * truncating can never cut a field the backend reads. */
static_assert(offsetof(struct native_heartbeat_record, metric_touch_gated_touchdown_count) ==
                  NATIVE_HEARTBEAT_TRANSMIT_SIZE,
              "truncation would cut a metric the version-3 backend layout includes");
