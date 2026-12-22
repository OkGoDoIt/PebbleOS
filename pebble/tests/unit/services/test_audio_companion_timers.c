/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <pbl/settings/settings.h>

#include <fake_pbl_malloc.h>
#include <fake_pfs.h>
#include <fake_rtc.h>
#include <fake_spi_flash.h>
#include <pbl_test.h>
#include <pebble/process_management/app_manager.h>
#include <pebble/process_management/worker_manager.h>
#include <pebble/services/audio_companion/watch_actions.h>
#include <pebble/services/persist.h>
#include <pebble/services/wakeup.h>

static struct pbl_settings_file s_file;
static bool s_installed;
static bool s_running;
static bool s_worker_running;
static bool s_wakeup_ok;
static time_t s_deadline;
static Uuid s_uuid;
static PebbleProcessMd s_md;

AppInstallId app_install_get_id_for_uuid(const Uuid *uuid) {
  s_uuid = *uuid;
  return s_installed ? 42 : INSTALL_ID_INVALID;
}
const PebbleProcessMd *app_manager_get_current_app_md(void) {
  s_md.uuid = s_uuid;
  return s_running ? &s_md : NULL;
}
const PebbleProcessMd *worker_manager_get_current_worker_md(void) {
  s_md.uuid = s_uuid;
  return s_worker_running ? &s_md : NULL;
}
void persist_service_client_open(const Uuid *uuid) {
  pbl_test_assert_ok(pbl_settings_open(&s_file, "/native-timers", 4096));
}
void persist_service_client_close(const Uuid *uuid) {
  pbl_settings_close(&s_file);
}
struct pbl_settings_file *persist_service_lock_and_get_store(const Uuid *uuid) {
  return &s_file;
}
void persist_service_unlock_store(struct pbl_settings_file *file) {
}
int wakeup_replace_app_deadline(const Uuid *uuid, time_t timestamp) {
  if (!s_wakeup_ok) {
    return -ENOSPC;
  }
  s_deadline = timestamp;
  return 0;
}

PBL_TEST_SETUP(audio_companion_timers) {
  fake_spi_flash_init(0, 0x1000000);
  fake_pfs_mount();
  fake_rtc_init(0, 1800000000);
  s_installed = true;
  s_running = false;
  s_worker_running = false;
  s_wakeup_ok = true;
  s_deadline = 0;
}

static bool run(int op, uint32_t id, int seconds, const char *label, char *text) {
  WatchActionRequest request = {
    .kind = AudioCompanionWatchActionNativeTimers,
    .timers = {.operation = op, .id = id, .seconds = seconds, .label_present = label != NULL}
  };
  if (label) {
    strncpy(request.timers.label, label, sizeof(request.timers.label) - 1);
  }
  text[0] = 0;
  return watch_actions_native_timers(&request, text, 161);
}

static void read_record(uint32_t key, void *value, size_t size) {
  persist_service_client_open(&s_uuid);
  pbl_test_assert_eq(pbl_settings_get_len(&s_file, &key, sizeof(key)), size);
  pbl_test_assert_ok(pbl_settings_get(&s_file, &key, sizeof(key), value, size));
  persist_service_client_close(&s_uuid);
}

PBL_TEST(audio_companion_timers, native_format_lifecycle_and_reopen) {
  char text[161];
  pbl_test_assert(run(1, 0, 90, NULL, text));
  uint32_t id = strtoul(text, NULL, 10);
  pbl_test_assert(id > 0);
  pbl_test_assert_eq(s_deadline, 1800000091);
  int32_t count;
  uint8_t record[41];
  read_record(72445846, &count, 4);
  read_record(72445847, record, sizeof(record));
  pbl_test_assert_eq(count, 1);
  int64_t start, duration;
  memcpy(&start, record, 8);
  memcpy(&duration, record + 8, 8);
  pbl_test_assert(start == 1800000000000LL && duration == 90000);
  pbl_test_assert_eq(record[36], 0); // Same packed paused byte read by the shipping Timer app.
  fake_rtc_init(0, 1800000010);
  pbl_test_assert(run(3, id, 0, NULL, text));
  pbl_test_assert(strstr(text, ",2,80000,90\n"));
  pbl_test_assert_eq(s_deadline, 0);
  fake_rtc_init(0, 1800000030);
  pbl_test_assert(run(2, id, 0, NULL, text));
  pbl_test_assert(strstr(text, ",2,80000,90\n"));
  pbl_test_assert(run(5, id, 120, NULL, text));
  pbl_test_assert(strstr(text, ",2,120000,120\n"));
  pbl_test_assert(run(4, id, 0, NULL, text));
  pbl_test_assert_eq(s_deadline, 1800000151);
  fake_rtc_init(0, 1800000200);
  pbl_test_assert(run(2, id, 0, NULL, text));
  pbl_test_assert(strstr(text, ",3,0,120\n"));
  pbl_test_assert(run(6, id, 0, NULL, text));
  pbl_test_assert_eq(s_deadline, 1800000321);
  pbl_test_assert(run(7, id, 0, NULL, text));
  pbl_test_assert(run(0, 0, 0, NULL, text));
  pbl_test_assert_str_eq(text, "");
  pbl_test_assert(!run(2, id, 0, NULL, text));
}

PBL_TEST(audio_companion_timers, preserves_native_preferences_and_never_overwrites_full_list) {
  char text[161];
  persist_service_client_open(&s_uuid);
  uint32_t sound_key = 76863;
  uint8_t sound = 1;
  pbl_test_assert_ok(pbl_settings_set(&s_file, &sound_key, 4, &sound, 1));
  persist_service_client_close(&s_uuid);
  uint32_t first = 0;
  for (int i = 0; i < 8; ++i) {
    pbl_test_assert(run(1, 0, 60, NULL, text));
    uint32_t id = strtoul(text, NULL, 10);
    if (!i) {
      first = id;
    } else {
      pbl_test_assert(id > first);
    }
  }
  pbl_test_assert(!run(1, 0, 60, NULL, text));
  pbl_test_assert(strstr(text, "full:"));
  pbl_test_assert(run(7, first, 0, NULL, text));
  int32_t count;
  read_record(72445846, &count, 4);
  pbl_test_assert_eq(count, 7);
  read_record(sound_key, &sound, 1);
  pbl_test_assert_eq(sound, 1);
  pbl_test_assert(run(0, 0, 0, NULL, text));
  pbl_test_assert(strtoul(text, NULL, 10) != first);
}

PBL_TEST(audio_companion_timers,
         refuses_unavailable_running_labels_corruption_and_unscheduled_writes) {
  char text[161];
  s_installed = false;
  pbl_test_assert(!run(1, 0, 60, NULL, text));
  s_installed = true;
  s_running = true;
  pbl_test_assert(!run(1, 0, 60, NULL, text));
  s_running = false;
  s_worker_running = true;
  pbl_test_assert(!run(1, 0, 60, NULL, text));
  pbl_test_assert(strstr(text, "busy:"));
  s_worker_running = false;
  pbl_test_assert(!run(1, 0, 60, "Tea", text));
  s_wakeup_ok = false;
  pbl_test_assert(!run(1, 0, 60, NULL, text));
  s_wakeup_ok = true;
  pbl_test_assert(run(0, 0, 0, NULL, text));
  pbl_test_assert_str_eq(text, "");
  pbl_test_assert(run(1, 0, 60, NULL, text));
  persist_service_client_open(&s_uuid);
  uint32_t key = 72445847;
  uint8_t foreign[37] = {0};
  pbl_test_assert_ok(pbl_settings_set(&s_file, &key, 4, foreign, sizeof(foreign)));
  persist_service_client_close(&s_uuid);
  pbl_test_assert(!run(1, 0, 60, NULL, text));
  pbl_test_assert(strstr(text, "incompatible_data:"));
  read_record(key, foreign, sizeof(foreign));
}
