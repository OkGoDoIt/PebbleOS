/* SPDX-License-Identifier: Apache-2.0 */

#include "stubs_logging.h"

#include <string.h>

#include <pbl_test.h>
#include <pebble/core/pebble_tasks.h>
#include <pebble/services/audio_companion/reboot_trace.h>
#include <pebble/system/reboot_reason.h>

static AudioCompanionRebootTrace s_trace;

PBL_TEST_SETUP(audio_companion_reboot_trace) {
  audio_companion_reboot_trace_clear(&s_trace);
}

PBL_TEST_TEARDOWN(audio_companion_reboot_trace) {
}

PBL_TEST(audio_companion_reboot_trace, cleared_is_empty) {
  pbl_test_assert(audio_companion_reboot_trace_is_valid(&s_trace));
  pbl_test_assert_eq(s_trace.count, 0);
  pbl_test_assert_eq(s_trace.total_reboots, 0);
  pbl_test_assert_eq(s_trace.total_error_reboots, 0);
  pbl_test_assert(audio_companion_reboot_trace_newest(&s_trace) == NULL);
}

PBL_TEST(audio_companion_reboot_trace, error_classification) {
  // Benign / intentional restarts are not faults.
  pbl_test_assert(!audio_companion_reboot_trace_is_error_reason(RebootReasonCode_Unknown));
  pbl_test_assert(!audio_companion_reboot_trace_is_error_reason(RebootReasonCode_SoftwareUpdate));
  pbl_test_assert(!audio_companion_reboot_trace_is_error_reason(RebootReasonCode_ShutdownMenuItem));
  pbl_test_assert(!audio_companion_reboot_trace_is_error_reason(RebootReasonCode_ForcedCoreDump));
  // Crash / fault classes are.
  pbl_test_assert(audio_companion_reboot_trace_is_error_reason(RebootReasonCode_Watchdog));
  pbl_test_assert(audio_companion_reboot_trace_is_error_reason(RebootReasonCode_Assert));
  pbl_test_assert(audio_companion_reboot_trace_is_error_reason(RebootReasonCode_StackOverflow));
  pbl_test_assert(audio_companion_reboot_trace_is_error_reason(RebootReasonCode_HardFault));
  pbl_test_assert(audio_companion_reboot_trace_is_error_reason(RebootReasonCode_EventQueueFull));
  pbl_test_assert(audio_companion_reboot_trace_is_error_reason(RebootReasonCode_OutOfMemory));
}

PBL_TEST(audio_companion_reboot_trace, records_newest) {
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_EventQueueFull, true, 1000, NULL);
  const AudioCompanionRebootTraceEntry *newest = audio_companion_reboot_trace_newest(&s_trace);
  pbl_test_assert(newest != NULL);
  pbl_test_assert_eq(newest->reason_code, RebootReasonCode_EventQueueFull);
  pbl_test_assert_eq(newest->boot_wall_time, 1000);
  pbl_test_assert(newest->flags & AudioCompanionRebootTraceFlagEnabled);
  pbl_test_assert_eq(s_trace.count, 1);
  pbl_test_assert_eq(s_trace.total_reboots, 1);
  pbl_test_assert_eq(s_trace.total_error_reboots, 1);
}

PBL_TEST(audio_companion_reboot_trace, enabled_flag_reflects_pref) {
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, false, 7, NULL);
  const AudioCompanionRebootTraceEntry *newest = audio_companion_reboot_trace_newest(&s_trace);
  pbl_test_assert((newest->flags & AudioCompanionRebootTraceFlagEnabled) == 0);
}

PBL_TEST(audio_companion_reboot_trace, benign_not_counted_as_fault) {
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_SoftwareUpdate, true, 1, NULL);
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 2, NULL);
  pbl_test_assert_eq(s_trace.total_reboots, 2);
  pbl_test_assert_eq(s_trace.total_error_reboots, 1);
}

PBL_TEST(audio_companion_reboot_trace, ring_evicts_oldest) {
  // Fill past capacity; the newest entries must survive and ordering stay sane.
  const int total = AUDIO_COMPANION_REBOOT_TRACE_ENTRIES + 3;
  for (int i = 0; i < total; i++) {
    audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true,
                                        (uint32_t)(100 + i), NULL);
  }
  pbl_test_assert_eq(s_trace.count, AUDIO_COMPANION_REBOOT_TRACE_ENTRIES);
  pbl_test_assert_eq(s_trace.total_reboots, total);
  pbl_test_assert_eq(s_trace.total_error_reboots, total);
  // Newest entry is the last one recorded.
  const AudioCompanionRebootTraceEntry *newest = audio_companion_reboot_trace_newest(&s_trace);
  pbl_test_assert_eq(newest->boot_wall_time, (uint32_t)(100 + total - 1));
  // The oldest surviving entry should be total-ENTRIES, not the very first.
  const uint8_t oldest_idx = s_trace.head;
  pbl_test_assert_eq(s_trace.entries[oldest_idx].boot_wall_time,
                     (uint32_t)(100 + total - AUDIO_COMPANION_REBOOT_TRACE_ENTRIES));
}

PBL_TEST(audio_companion_reboot_trace, counts_saturate) {
  s_trace.total_reboots = 0xFFFF;
  s_trace.total_error_reboots = 0xFFFF;
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 1, NULL);
  pbl_test_assert_eq(s_trace.total_reboots, 0xFFFF);
  pbl_test_assert_eq(s_trace.total_error_reboots, 0xFFFF);
}

PBL_TEST(audio_companion_reboot_trace, invalid_blob_resets) {
  // Simulate a garbage/old-version persisted blob: record() must start fresh
  // rather than trusting bogus indices.
  memset(&s_trace, 0xAB, sizeof(s_trace));
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_HardFault, true, 42, NULL);
  pbl_test_assert(audio_companion_reboot_trace_is_valid(&s_trace));
  pbl_test_assert_eq(s_trace.count, 1);
  pbl_test_assert_eq(s_trace.total_reboots, 1);
  const AudioCompanionRebootTraceEntry *newest = audio_companion_reboot_trace_newest(&s_trace);
  pbl_test_assert_eq(newest->reason_code, RebootReasonCode_HardFault);
}

PBL_TEST(audio_companion_reboot_trace, reason_names_present) {
  pbl_test_assert(
      strlen(audio_companion_reboot_trace_reason_name(RebootReasonCode_EventQueueFull)) > 0);
  pbl_test_assert(strlen(audio_companion_reboot_trace_reason_name(RebootReasonCode_Watchdog)) > 0);
  pbl_test_assert(strlen(audio_companion_reboot_trace_reason_name(250)) > 0);
}

PBL_TEST(audio_companion_reboot_trace, records_watchdog_detail) {
  // "Watchdog" alone is the fault class, not the culprit. The OS latches which watched tasks
  // failed to check in plus the stuck PC/LR, and the ring has to carry that through.
  const AudioCompanionRebootTraceDetail detail = {
    .watchdog_bits = 0x01, // KernelMain checked in
    .watchdog_mask = 0x03, // KernelMain + KernelBackground watched
    .fault_pc = 0x0801a2c4,
    .fault_lr = 0x0801a1f0,
    .fault_extra = 0x0800e3a8,
  };
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 5, &detail);

  const AudioCompanionRebootTraceEntry *newest = audio_companion_reboot_trace_newest(&s_trace);
  pbl_test_assert(newest != NULL);
  pbl_test_assert_eq(newest->watchdog_bits, 0x01);
  pbl_test_assert_eq(newest->watchdog_mask, 0x03);
  pbl_test_assert_eq(newest->fault_pc, 0x0801a2c4);
  pbl_test_assert_eq(newest->fault_lr, 0x0801a1f0);
  pbl_test_assert_eq(newest->fault_extra, 0x0800e3a8);
  pbl_test_assert_str_eq(audio_companion_reboot_trace_stuck_task_name(newest), "KernelBG");
}

PBL_TEST(audio_companion_reboot_trace, stuck_task_name_absent_without_detail) {
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 5, NULL);
  const AudioCompanionRebootTraceEntry *newest = audio_companion_reboot_trace_newest(&s_trace);
  pbl_test_assert(audio_companion_reboot_trace_stuck_task_name(newest) == NULL);
  pbl_test_assert(audio_companion_reboot_trace_stuck_task_name(NULL) == NULL);

  // Everything checked in: nothing to name, and we must not invent a culprit.
  const AudioCompanionRebootTraceDetail all_fed = {.watchdog_bits = 0x03, .watchdog_mask = 0x03};
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 6, &all_fed);
  pbl_test_assert(audio_companion_reboot_trace_stuck_task_name(
                      audio_companion_reboot_trace_newest(&s_trace)) == NULL);
}

PBL_TEST(audio_companion_reboot_trace, stuck_task_prefers_lowest_priority) {
  // A stalled high-priority task starves the lower-priority ones, so when several are missing the
  // lowest-priority watched task is the one that explains the reset.
  const AudioCompanionRebootTraceDetail detail = {
    .watchdog_bits = 0x00,
    .watchdog_mask = 0x03, // both KernelMain and KernelBackground missing
  };
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 9, &detail);
  pbl_test_assert_str_eq(
      audio_companion_reboot_trace_stuck_task_name(audio_companion_reboot_trace_newest(&s_trace)),
      "KernelBG");
}

PBL_TEST(audio_companion_reboot_trace, last_fault_survives_benign_reboots) {
  // Recovering from a crash means reloading firmware, which used to push the crash straight out
  // of a six-deep ring. The sticky slot must outlive any number of ordinary restarts.
  const AudioCompanionRebootTraceDetail detail = {
    .watchdog_bits = 0x01,
    .watchdog_mask = 0x03,
    .fault_pc = 0x0801beef,
    .fault_lr = 0x0801cafe,
  };
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 1000, &detail);

  for (int i = 0; i < AUDIO_COMPANION_REBOOT_TRACE_ENTRIES + 2; i++) {
    audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_SoftwareUpdate, true,
                                        (uint32_t)(2000 + i), NULL);
  }

  // Evicted from the ring...
  for (uint8_t i = 0; i < AUDIO_COMPANION_REBOOT_TRACE_ENTRIES; i++) {
    const AudioCompanionRebootTraceEntry *entry = audio_companion_reboot_trace_at(&s_trace, i);
    pbl_test_assert(!entry || entry->reason_code != RebootReasonCode_Watchdog);
  }
  // ...but still reportable.
  const AudioCompanionRebootTraceEntry *fault = audio_companion_reboot_trace_last_fault(&s_trace);
  pbl_test_assert(fault != NULL);
  pbl_test_assert_eq(fault->reason_code, RebootReasonCode_Watchdog);
  pbl_test_assert_eq(fault->fault_pc, 0x0801beef);
  pbl_test_assert_str_eq(audio_companion_reboot_trace_stuck_task_name(fault), "KernelBG");
}

PBL_TEST(audio_companion_reboot_trace, no_fault_reported_when_none_recorded) {
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_SoftwareUpdate, true, 10, NULL);
  pbl_test_assert(audio_companion_reboot_trace_last_fault(&s_trace) == NULL);
}

PBL_TEST(audio_companion_reboot_trace, records_session_length_before_fault) {
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_SoftwareUpdate, true, 1000, NULL);
  // Crash a day later: the gap between boots is how long that session survived.
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 1000 + 86400,
                                      NULL);
  pbl_test_assert_eq(s_trace.last_fault_session_seconds, 86400);

  // A boot loop looks completely different, and must overwrite the previous fault.
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 1000 + 86430,
                                      NULL);
  pbl_test_assert_eq(s_trace.last_fault_session_seconds, 30);
}

PBL_TEST(audio_companion_reboot_trace, session_length_unknown_on_clock_jump) {
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_SoftwareUpdate, true, 5000, NULL);
  // RTC went backwards across the reboot: report unknown rather than a bogus duration.
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 100, NULL);
  pbl_test_assert_eq(s_trace.last_fault_session_seconds, 0);
}

PBL_TEST(audio_companion_reboot_trace, at_indexes_from_newest) {
  for (int i = 0; i < 3; i++) {
    audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true,
                                        (uint32_t)(100 + i), NULL);
  }
  pbl_test_assert_eq(audio_companion_reboot_trace_at(&s_trace, 0)->boot_wall_time, 102);
  pbl_test_assert_eq(audio_companion_reboot_trace_at(&s_trace, 1)->boot_wall_time, 101);
  pbl_test_assert_eq(audio_companion_reboot_trace_at(&s_trace, 2)->boot_wall_time, 100);
  pbl_test_assert(audio_companion_reboot_trace_at(&s_trace, 3) == NULL);
  pbl_test_assert(audio_companion_reboot_trace_at(NULL, 0) == NULL);
}

PBL_TEST(audio_companion_reboot_trace, stuck_tasks_lists_all_of_them) {
  char buf[40];

  // Only KernelBackground missing.
  const AudioCompanionRebootTraceDetail one = {.watchdog_bits = 0x01, .watchdog_mask = 0x03};
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 100, &one);
  audio_companion_reboot_trace_stuck_tasks(audio_companion_reboot_trace_newest(&s_trace), buf,
                                           sizeof(buf));
  pbl_test_assert_str_eq(buf, "KernelBG");

  // KernelBackground and NewTimers both missing: a stalled timer task also stops the callback
  // that feeds KernelBG while it is idle, so reporting only one of them hides the real story.
  const AudioCompanionRebootTraceDetail both = {
    .watchdog_bits = 0x00,
    .watchdog_mask = (uint8_t)((1 << PebbleTask_SysWorkq) | (1 << PebbleTask_SysWorkqHigh)),
  };
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 200, &both);
  audio_companion_reboot_trace_stuck_tasks(audio_companion_reboot_trace_newest(&s_trace), buf,
                                           sizeof(buf));
  pbl_test_assert_str_eq(buf, "KernelBG+Timers");

  // No watchdog detail at all: empty, not a guess.
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_HardFault, true, 300, NULL);
  audio_companion_reboot_trace_stuck_tasks(audio_companion_reboot_trace_newest(&s_trace), buf,
                                           sizeof(buf));
  pbl_test_assert_str_eq(buf, "");
  audio_companion_reboot_trace_stuck_tasks(NULL, buf, sizeof(buf));
  pbl_test_assert_str_eq(buf, "");
}

PBL_TEST(audio_companion_reboot_trace, stuck_tasks_truncates_safely) {
  const AudioCompanionRebootTraceDetail both = {
    .watchdog_bits = 0x00,
    .watchdog_mask = (uint8_t)((1 << PebbleTask_SysWorkq) | (1 << PebbleTask_SysWorkqHigh)),
  };
  audio_companion_reboot_trace_record(&s_trace, RebootReasonCode_Watchdog, true, 100, &both);
  char small[10]; // fits "KernelBG" and its terminator, but not "+Timers"
  audio_companion_reboot_trace_stuck_tasks(audio_companion_reboot_trace_newest(&s_trace), small,
                                           sizeof(small));
  pbl_test_assert_str_eq(small, "KernelBG");
}

// The consecutive-fault run is what stands background audio down, so what feeds it matters.
//
// The counter is not audio-specific: audio_companion_reboot_trace_is_error_reason() returns true
// for every reason at or above RebootReasonCode_Watchdog -- Assert, StackOverflow, HardFault,
// LauncherPanic, AppHardFault, EventQueueFull, OutOfMemory and the rest. A fault that happened
// while the feature was switched OFF cannot have been caused by it.
PBL_TEST(audio_companion_reboot_trace, faults_with_the_feature_off_do_not_count) {
  AudioCompanionRebootTrace trace;
  memset(&trace, 0, sizeof(trace));

  for (int i = 0; i < 5; i++) {
    audio_companion_reboot_trace_record(&trace, RebootReasonCode_HardFault, false, 10 + i, NULL);
  }
  pbl_test_assert_eq(trace.consecutive_fault_boots, 0);
  // Still recorded as history — only the stand-down counter is narrowed.
  pbl_test_assert_eq(trace.total_error_reboots, 5);

  // With the feature on, the same faults do count.
  audio_companion_reboot_trace_record(&trace, RebootReasonCode_HardFault, true, 20, NULL);
  pbl_test_assert_eq(trace.consecutive_fault_boots, 1);
}

// A restart someone ASKED for is not evidence of instability, and used to leave a partial run
// standing across it — so a firmware update in the middle of an unrelated rough patch could let
// the next fault tip the feature off.
PBL_TEST(audio_companion_reboot_trace, a_deliberate_restart_ends_a_fault_run) {
  AudioCompanionRebootTrace trace;
  memset(&trace, 0, sizeof(trace));

  audio_companion_reboot_trace_record(&trace, RebootReasonCode_HardFault, true, 10, NULL);
  audio_companion_reboot_trace_record(&trace, RebootReasonCode_HardFault, true, 10, NULL);
  pbl_test_assert_eq(trace.consecutive_fault_boots, 2);

  audio_companion_reboot_trace_record(&trace, RebootReasonCode_SoftwareUpdate, true, 10, NULL);
  pbl_test_assert_eq(trace.consecutive_fault_boots, 0);

  audio_companion_reboot_trace_record(&trace, RebootReasonCode_ShutdownMenuItem, true, 10, NULL);
  pbl_test_assert_eq(trace.consecutive_fault_boots, 0);
}

// The task watchdog records channel masks; channels follow registration order, so they are read
// back through the map of the boot that reset.
PBL_TEST(audio_companion_reboot_trace, tasks_from_channels_follow_the_map) {
  uint8_t map[AUDIO_COMPANION_WDT_CHANNELS];
  memset(map, AUDIO_COMPANION_WDT_CHANNEL_NONE, sizeof(map));
  map[0] = PebbleTask_SysWorkqHigh;
  map[1] = PebbleTask_SysWorkq;
  map[2] = PebbleTask_Main;

  uint8_t bits = 0xaa;
  uint8_t mask = 0xaa;
  // Channel 1 (KernelBackground) did not feed.
  pbl_test_assert(audio_companion_reboot_trace_tasks_from_channels(0x05, 0x07, map, &bits, &mask));
  pbl_test_assert_eq(
      mask, (1 << PebbleTask_SysWorkqHigh) | (1 << PebbleTask_SysWorkq) | (1 << PebbleTask_Main));
  pbl_test_assert_eq(bits, (1 << PebbleTask_SysWorkqHigh) | (1 << PebbleTask_Main));
}

PBL_TEST(audio_companion_reboot_trace, tasks_from_channels_leaves_out_historical_task_id) {
  uint8_t map[AUDIO_COMPANION_WDT_CHANNELS];
  memset(map, AUDIO_COMPANION_WDT_CHANNEL_NONE, sizeof(map));
  map[0] = 8; // PULSE in persisted maps from older firmware.
  map[1] = PebbleTask_SysWorkq;

  uint8_t bits;
  uint8_t mask;
  pbl_test_assert(audio_companion_reboot_trace_tasks_from_channels(0x01, 0x03, map, &bits, &mask));
  pbl_test_assert_eq(mask, 1 << PebbleTask_SysWorkq);
  pbl_test_assert_eq(bits, 0);
}

PBL_TEST(audio_companion_reboot_trace, tasks_from_channels_refuses_to_guess) {
  uint8_t map[AUDIO_COMPANION_WDT_CHANNELS];
  memset(map, AUDIO_COMPANION_WDT_CHANNEL_NONE, sizeof(map));
  map[0] = PebbleTask_SysWorkqHigh;

  uint8_t bits = 0xaa;
  uint8_t mask = 0xaa;
  // Channel 1 is active but the map does not say whose it was.
  pbl_test_assert(!audio_companion_reboot_trace_tasks_from_channels(0x01, 0x03, map, &bits, &mask));
  pbl_test_assert_eq(bits, 0);
  pbl_test_assert_eq(mask, 0);
  pbl_test_assert(
      !audio_companion_reboot_trace_tasks_from_channels(0x01, 0x01, NULL, &bits, &mask));
}

PBL_TEST(audio_companion_reboot_trace, hardware_watchdog_is_a_named_fault) {
  pbl_test_assert(
      audio_companion_reboot_trace_is_error_reason(AUDIO_COMPANION_REBOOT_REASON_HW_WATCHDOG));
  pbl_test_assert_str_eq(
      audio_companion_reboot_trace_reason_name(AUDIO_COMPANION_REBOOT_REASON_HW_WATCHDOG),
      "HW Watchdog");
}
