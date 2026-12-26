/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include <pbl/util/time.h>

#include <pbl_test.h>
#include <pebble/applib/ui/vibes.h>
#include <pebble/process_management/app_install_manager.h>
#include <pebble/process_management/app_manager.h>
#include <pebble/services/activity/activity.h>
#include <pebble/services/activity/activity_algorithm.h>
#include <pebble/services/alarms/alarm.h>
#include <pebble/services/audio_companion/watch_actions.h>
#include <pebble/services/music.h>
#include <pebble/services/time.h>
#include <pebble/services/vibe_pattern.h>

static AppInstallEntry s_apps[4];
static int s_launched, s_sent, s_pulses;
static MusicPlayState s_state;
static VibePatternOwner s_owner, s_cleared;

void app_install_enumerate_entries(AppInstallEnumerateCb cb, void *data) {
  for (int i = 0; i < 4; i++) {
    if (!cb(&s_apps[i], data))
      break;
  }
}
bool app_install_entry_is_hidden(const AppInstallEntry *entry) {
  return false;
}
bool app_install_entry_is_watchface(const AppInstallEntry *entry) {
  return false;
}
void app_manager_put_launch_app_event(const AppLaunchEventConfig *config) {
  s_launched = config->id;
}
bool music_is_command_supported(MusicCommand command) {
  return command == MusicCommandTogglePlayPause;
}
MusicPlayState music_get_playback_state(void) {
  return s_state;
}
void music_command_send(MusicCommand command) {
  s_sent++;
}
bool music_has_now_playing(void) {
  return false;
}
void main_work_call(void (*cb)(void *), void *data) {
  cb(data);
}
void vibes_cancel(void) {
}
void vibe_pattern_set_owner(VibePatternOwner owner) {
  s_owner = owner;
}
void vibe_pattern_clear_for_owner(VibePatternOwner owner) {
  s_cleared = owner;
}
void vibes_enqueue_custom_pattern(VibePattern pattern) {
  s_pulses = pattern.num_segments;
}
time_t watch_actions_quiet_until(void) {
  return 0;
}

PBL_TEST_SETUP(audio_companion_platform) {
  s_launched = -1;
  s_sent = 0;
  s_pulses = 0;
  s_owner = s_cleared = VibePatternOwner_Other;
  s_state = MusicPlayStateUnknown;
  memset(s_apps, 0, sizeof(s_apps));
  const char *names[] = {"Timer", "Timers", "Workout", "Weather"};
  for (int i = 0; i < 4; i++) {
    strcpy(s_apps[i].name, names[i]);
    s_apps[i].install_id = i + 1;
    s_apps[i].uuid.byte15 = i + 1;
  }
}

PBL_TEST(audio_companion_platform, ambiguous_names_never_launch_and_pages_preserve_ids) {
  char text[161];
  pbl_test_assert(!watch_actions_launch_app("Tim", text, sizeof(text)));
  pbl_test_assert_eq(s_launched, -1);
  pbl_test_assert(strstr(text, "ambiguous:") == text);
  pbl_test_assert(watch_actions_launch_app("Timer", text, sizeof(text)));
  pbl_test_assert_eq(s_launched, 1);
  WatchActionRequest request = {.kind = AudioCompanionWatchActionApps};
  pbl_test_assert(watch_actions_apps(&request, text, sizeof(text)));
  pbl_test_assert(strstr(text, "000000000001},Timer\n") != NULL);
  request.apps.offset = 3;
  pbl_test_assert(watch_actions_apps(&request, text, sizeof(text)));
  pbl_test_assert(strstr(text, "000000000004},Weather\n") != NULL);
  request.apps.offset = 4;
  pbl_test_assert(watch_actions_apps(&request, text, sizeof(text)));
  pbl_test_assert_str_eq(text, "");
}

PBL_TEST(audio_companion_platform, music_toggle_requires_known_state_and_skips_noop) {
  char text[161];
  pbl_test_assert(!watch_actions_music(AudioCompanionWatchMusicPlay, text, sizeof(text)));
  pbl_test_assert_eq(s_sent, 0);
  s_state = MusicPlayStatePlaying;
  pbl_test_assert(watch_actions_music(AudioCompanionWatchMusicPlay, text, sizeof(text)));
  pbl_test_assert_eq(s_sent, 0);
  pbl_test_assert(watch_actions_music(AudioCompanionWatchMusicPause, text, sizeof(text)));
  pbl_test_assert_eq(s_sent, 1);
}

PBL_TEST(audio_companion_platform, find_stop_is_scoped_and_zero_never_underflows) {
  watch_actions_find_watch(10);
  pbl_test_assert_eq(s_pulses, 19);
  pbl_test_assert_eq(s_owner, VibePatternOwner_MuseFind);
  watch_actions_find_watch(0);
  pbl_test_assert_eq(s_cleared, VibePatternOwner_MuseFind);
  pbl_test_assert_eq(s_pulses, 19);
  watch_actions_find_watch(255);
  pbl_test_assert_eq(s_pulses, 19);
}

#ifdef CONFIG_SERVICE_ACTIVITY
static uint8_t s_result_status;
static char s_result_text[161];

bool activity_tracking_on(void) {
  return true;
}
bool activity_prefs_heart_rate_is_enabled(void) {
  return true;
}
bool activity_get_metric(ActivityMetric metric, uint32_t history_len, int32_t *history) {
  for (uint32_t i = 0; i < history_len; i++) {
    history[i] = 70;
  }
  return true;
}
bool activity_algorithm_get_minute_history(HealthMinuteData *minute_data, uint32_t *num_records,
                                           time_t *utc_start) {
  return false;
}
time_t time_start_of_today(void) {
  return 0;
}
time_t time_util_get_midnight_of(time_t ts) {
  return 0;
}

PBL_TEST(audio_companion_platform, a_watch_without_the_sensor_never_reports_a_heart_rate) {
  char text[161];
  pbl_test_assert(watch_actions_health(AudioCompanionWatchHealthSteps, 1, text, sizeof(text)));
  pbl_test_assert_str_eq(text, "70");
  pbl_test_assert(!watch_actions_health(AudioCompanionWatchHealthHeartRate, 1, text, sizeof(text)));
  pbl_test_assert_str_eq(text, AUDIO_COMPANION_WATCH_HEALTH_NO_HEART_RATE_SENSOR);
  watch_actions_heart_rate_daily(4, 7);
  pbl_test_assert_eq(s_result_status, AudioCompanionWatchActionStatusFailed);
  pbl_test_assert_str_eq(s_result_text, AUDIO_COMPANION_WATCH_HEALTH_NO_HEART_RATE_SENSOR);
}
#else
PBL_TEST(audio_companion_platform, missing_activity_service_is_explicitly_unsupported) {
  char text[161];
  pbl_test_assert(!watch_actions_health(AudioCompanionWatchHealthSteps, 1, text, sizeof(text)));
  pbl_test_assert(strstr(text, "unsupported:") == text);
}
#endif

AlarmId alarm_create(const AlarmInfo *info) {
  return ALARM_INVALID_ID;
}
AudioCompanionServiceState audio_companion_get_state(void) {
  return AudioCompanionServiceStateIdle;
}
bool audio_companion_send_watch_action_result(uint8_t id, uint8_t status, uint8_t value,
                                              const char *text) {
#ifdef CONFIG_SERVICE_ACTIVITY
  s_result_status = status;
  strcpy(s_result_text, text);
#endif
  return true;
}
uint32_t do_not_disturb_manual_revision(void) {
  return 0;
}
void do_not_disturb_set_manually_enabled(bool enabled) {
}
uint8_t do_not_disturb_source_bits(void) {
  return 0;
}
uint8_t music_get_volume_percent(void) {
  return 60;
}
bool music_is_playback_state_reporting_supported(void) {
  return true;
}
bool music_is_volume_reporting_supported(void) {
  return true;
}
struct pbl_tm *pbl_localtime_r(const time_t *t, struct pbl_tm *result) {
  memset(result, 0, sizeof(*result));
  return result;
}
