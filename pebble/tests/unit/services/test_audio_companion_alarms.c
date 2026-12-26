/* SPDX-License-Identifier: Apache-2.0 */
#include "pebble/services/alarms/alarm.h"

#include <string.h>

#include <pbl_test.h>
#include <pebble/services/audio_companion/watch_actions.h>

static AlarmInfo s_alarms[10];
static bool s_exists[10];
static bool s_days[10][PBL_DAY_PER_WEEK];

bool alarm_get_info(AlarmId id, AlarmInfo *info) {
  if (id < 0 || id >= 10 || !s_exists[id])
    return false;
  *info = s_alarms[id];
  return true;
}
bool alarm_get_custom_days(AlarmId id, bool days[PBL_DAY_PER_WEEK]) {
  memcpy(days, s_days[id], sizeof(s_days[id]));
  return s_exists[id];
}
AlarmId alarm_create(const AlarmInfo *info) {
  for (int i = 0; i < 10; i++) {
    if (!s_exists[i]) {
      s_exists[i] = true;
      s_alarms[i] = *info;
      return i;
    }
  }
  pbl_test_assert(false);
  return ALARM_INVALID_ID;
}
void alarm_set_time(AlarmId id, int hour, int minute) {
  s_alarms[id].hour = hour;
  s_alarms[id].minute = minute;
  s_alarms[id].enabled = true;
}
void alarm_set_smart(AlarmId id, bool smart) {
  s_alarms[id].is_smart = smart;
  s_alarms[id].enabled = true;
}
void alarm_set_enabled(AlarmId id, bool enabled) {
  s_alarms[id].enabled = enabled;
}
void alarm_set_kind(AlarmId id, AlarmKind kind) {
  s_alarms[id].kind = kind;
}
void alarm_set_custom(AlarmId id, const bool days[PBL_DAY_PER_WEEK]) {
  s_alarms[id].kind = ALARM_KIND_CUSTOM;
  memcpy(s_days[id], days, sizeof(s_days[id]));
}
void alarm_set_sound_enabled(AlarmId id, bool enabled) {
  s_alarms[id].sound_enabled = enabled;
}
void alarm_set_vibrate_enabled(AlarmId id, bool enabled) {
  s_alarms[id].vibrate_enabled = enabled;
}
void alarm_set_tone(AlarmId id, AlarmTone tone) {
  s_alarms[id].tone = tone;
}
void alarm_delete(AlarmId id) {
  s_exists[id] = false;
}

PBL_TEST_SETUP(audio_companion_alarms) {
  memset(s_exists, 0, sizeof(s_exists));
  memset(s_alarms, 0, sizeof(s_alarms));
  memset(s_days, 0, sizeof(s_days));
}

static bool run(uint8_t op, uint8_t slot, uint8_t hour, uint8_t minute, uint8_t smart,
                uint8_t enabled, uint8_t *id, char *text) {
  WatchActionRequest request = {
    .kind = AudioCompanionWatchActionAlarms,
    .alarms = {
      .operation = op,
      .id = slot,
      .hour = hour,
      .minute = minute,
      .smart = smart,
      .enabled = enabled
    }
  };
  return watch_actions_alarms(&request, id, text, 161);
}

PBL_TEST(audio_companion_alarms, create_edit_list_delete_smart) {
  uint8_t id;
  char text[161];
  pbl_test_assert(run(1, 0, 11, 18, 1, 1, &id, text));
  pbl_test_assert_eq(id, 0);
  pbl_test_assert(s_alarms[0].is_smart && s_alarms[0].enabled && s_alarms[0].vibrate_enabled);
  pbl_test_assert_eq(s_alarms[0].kind, ALARM_KIND_JUST_ONCE);
  pbl_test_assert(run(2, 0, 255, 30, 255, 255, &id, text));
  pbl_test_assert_eq(s_alarms[0].hour, 11);
  pbl_test_assert_eq(s_alarms[0].minute, 30);
  pbl_test_assert(s_alarms[0].is_smart);
  pbl_test_assert(run(0, 0, 255, 255, 255, 255, &id, text));
  pbl_test_assert_str_eq(text, "0113011300\n");
  pbl_test_assert(run(3, 0, 255, 255, 255, 255, &id, text));
  pbl_test_assert(!s_exists[0]);
  pbl_test_assert(!run(2, 0, 7, 0, 255, 255, &id, text));
  pbl_test_assert(!run(3, 0, 255, 255, 255, 255, &id, text));
}

#ifdef CONFIG_SPEAKER
PBL_TEST(audio_companion_alarms, edit_preserves_disabled_recurring_and_sound) {
  uint8_t id;
  char text[161];
  s_exists[3] = true;
  s_alarms[3] = (AlarmInfo){
    .hour = 7,
    .minute = 30,
    .kind = ALARM_KIND_CUSTOM,
    .enabled = false,
    .is_smart = true,
    .sound_enabled = true,
    .tone = AlarmTone_Chime
  };
  s_days[3][1] = true;
  pbl_test_assert(run(2, 3, 8, 255, 0, 255, &id, text));
  pbl_test_assert_eq(s_alarms[3].hour, 8);
  pbl_test_assert_eq(s_alarms[3].minute, 30);
  pbl_test_assert(!s_alarms[3].enabled && !s_alarms[3].is_smart);
  pbl_test_assert(s_alarms[3].sound_enabled && s_days[3][1]);
  pbl_test_assert_eq(s_alarms[3].kind, ALARM_KIND_CUSTOM);
  pbl_test_assert_eq(s_alarms[3].tone, AlarmTone_Chime);
}

#endif

PBL_TEST(audio_companion_alarms, ten_alarms_fit_and_full_create_fails) {
  uint8_t id;
  char text[161];
  for (int i = 0; i < 10; i++) {
    pbl_test_assert(run(1, 0, 23, 59, i % 2, 1, &id, text));
    pbl_test_assert_eq(id, i);
  }
  pbl_test_assert(!run(1, 0, 12, 0, 1, 1, &id, text));
  pbl_test_assert(run(0, 0, 255, 255, 255, 255, &id, text));
  pbl_test_assert_eq(strlen(text), 110);
}

#ifdef CONFIG_SPEAKER
PBL_TEST(audio_companion_alarms, custom_recurrence_options_and_verified_partial_edit) {
  uint8_t id;
  char text[161];
  WatchActionRequest request = {
    .kind = AudioCompanionWatchActionAlarmsFull,
    .alarms = {
      .operation = 1,
      .hour = 6,
      .minute = 45,
      .smart = 1,
      .enabled = 0,
      .recurrence = 4,
      .days = 0x22,
      .sound = 1,
      .vibrate = 0,
      .tone = 2
    }
  };
  pbl_test_assert(watch_actions_alarms(&request, &id, text, sizeof(text)));
  pbl_test_assert_str_eq(text, "0064510422102\n");
  request.alarms = (typeof(request.alarms)){
    .operation = 2,
    .id = id,
    .hour = 255,
    .minute = 50,
    .smart = 255,
    .enabled = 255,
    .recurrence = 255,
    .days = 255,
    .sound = 255,
    .vibrate = 255,
    .tone = 255
  };
  pbl_test_assert(watch_actions_alarms(&request, &id, text, sizeof(text)));
  pbl_test_assert_str_eq(text, "0065010422102\n");
  request.alarms.operation = 4;
  pbl_test_assert(watch_actions_alarms(&request, &id, text, sizeof(text)));
  pbl_test_assert_str_eq(text, "0065010422102\n");
  for (int i = 1; i < 10; ++i) {
    s_exists[i] = true;
    s_alarms[i] = s_alarms[0];
    memcpy(s_days[i], s_days[0], sizeof(s_days[i]));
  }
  request.alarms.operation = 0;
  pbl_test_assert(watch_actions_alarms(&request, &id, text, sizeof(text)));
  pbl_test_assert_eq(strlen(text), 140);
}
#else
PBL_TEST(audio_companion_alarms, sound_becomes_vibration_without_a_speaker) {
  uint8_t id;
  char text[161];
  WatchActionRequest request = {
    .kind = AudioCompanionWatchActionAlarmsFull,
    .alarms = {
      .operation = 1,
      .hour = 6,
      .minute = 45,
      .smart = 0,
      .enabled = 1,
      .recurrence = 3,
      .days = 255,
      .sound = 1,
      .vibrate = 0,
      .tone = 2
    }
  };
  pbl_test_assert(watch_actions_alarms(&request, &id, text, sizeof(text)));
  pbl_test_assert(s_alarms[id].vibrate_enabled && !s_alarms[id].sound_enabled);
  pbl_test_assert_eq(text[10], '0');
  pbl_test_assert_eq(text[11], '1');

  // One that was asked to do neither stays silent.
  request.alarms.sound = 0;
  pbl_test_assert(watch_actions_alarms(&request, &id, text, sizeof(text)));
  pbl_test_assert(!s_alarms[id].vibrate_enabled && !s_alarms[id].sound_enabled);
}
#endif
