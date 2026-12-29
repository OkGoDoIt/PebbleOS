/* SPDX-License-Identifier: Apache-2.0 */

#include "audio_companion_fake_timers.h"
#include "fake_mutex.h"
#include "fake_pbl_malloc.h"
#include "fake_ram.h"
#include "pbl/bluetooth/audio_companion.h"
#include "pebble/services/audio_companion.h"
#include "pebble/services/audio_companion_private.h"
#include "pebble/services/battery/battery_state.h"
#include "pebble/services/runlevel_impl.h"
#include "stubs_logging.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pbl/drivers/watchdog.h>
#include <pbl/kernel/time.h>
#include <pbl/task_wdt/task_wdt.h>
#include <pbl/wire/wire.h>

#include <pbl_test.h>
#include <pebble/core/pebble_tasks.h>
#include <pebble/services/audio_companion/auth.h>
#include <pebble/services/audio_companion/memory_trial.h>
#include <pebble/services/audio_companion/presence.h>
#include <pebble/services/audio_companion/reboot_trace.h>
#include <pebble/services/audio_companion/spool.h>
#include <pebble/services/mic_manager.h>
#include <pebble/services/voice/voice_speex.h>
#include <pebble/system/reboot_reason.h>

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
#include <services/audio_companion/power.h>

// Force both individual 32-bit wraps and totals beyond a counter's range.
uint32_t arch_cycle_get_32(void) {
  static uint32_t cycles;
  cycles += 20000000U;
  return cycles;
}

void audio_companion_power_poll(void *data) {
}
#endif

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
#include <pbl/crc/crc.h>
#include <pbl/drivers/audio/driver.h>

#include <pebble/services/audio_companion/dual_mic_test.h>
#endif

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
#include <pebble/core/event_loop.h>
#include <pebble/services/audio_companion/watch_actions.h>

struct pbl_delayed_work *audio_companion_test_get_ptt_quiet_timer(void);

// KernelMain stands in for itself: callbacks queue here and run when a test says so.
#define MAX_LAUNCHER_CALLBACKS (16)
static struct {
  pbl_work_call_fn_t callback;
  void *data;
} s_launcher_callbacks[MAX_LAUNCHER_CALLBACKS];
static int s_launcher_callback_count;

void main_work_call(pbl_work_call_fn_t callback, void *data) {
  pbl_test_assert(s_launcher_callback_count < MAX_LAUNCHER_CALLBACKS);
  s_launcher_callbacks[s_launcher_callback_count].callback = callback;
  s_launcher_callbacks[s_launcher_callback_count].data = data;
  s_launcher_callback_count++;
}

static void prv_run_launcher_callbacks(void) {
  while (s_launcher_callback_count > 0) {
    const pbl_work_call_fn_t callback = s_launcher_callbacks[0].callback;
    void *data = s_launcher_callbacks[0].data;
    memmove(&s_launcher_callbacks[0], &s_launcher_callbacks[1],
            sizeof(s_launcher_callbacks[0]) * (size_t)(s_launcher_callback_count - 1));
    s_launcher_callback_count--;
    callback(data);
  }
}

static int s_native_timer_calls;
static WatchActionRequest s_native_timer_request;
bool watch_actions_native_timers(const WatchActionRequest *request, char *text, size_t size) {
  s_native_timer_calls++;
  s_native_timer_request = *request;
  snprintf(text, size, "42,1,90000,90\n");
  return true;
}

static bool s_alarm_succeeds;
static int s_alarm_hour;
static int s_alarm_minute;

bool watch_actions_alarms(const WatchActionRequest *request, uint8_t *id, char *text,
                          size_t text_size) {
  *id = 2;
  text[0] = '\0';
  return true;
}

bool watch_actions_create_alarm(uint8_t hour, uint8_t minute) {
  s_alarm_hour = hour;
  s_alarm_minute = minute;
  return s_alarm_succeeds;
}

static int s_music_command;
static bool s_music_connected;
static bool s_quiet_time_on;
static int s_quiet_time_calls;
static char s_launched_app[64];
static int s_find_seconds;

bool watch_actions_music(uint8_t command, char *text, size_t text_size) {
  s_music_command = command;
  if (text_size) {
    snprintf(text, text_size, "%s", s_music_connected ? "Clair de lune\nDebussy" : "");
  }
  return s_music_connected;
}

uint32_t watch_actions_quiet_revision(void) {
  return s_quiet_time_calls;
}
bool watch_actions_inspect(uint8_t section, char *text, size_t size) {
  return true;
}
bool watch_actions_apps(const WatchActionRequest *request, char *text, size_t size) {
  return true;
}
void watch_actions_set_quiet_time(bool on) {
  s_quiet_time_on = on;
  s_quiet_time_calls++;
}

static uint8_t s_heart_rate_days;
void watch_actions_heart_rate_daily(uint8_t action_id, uint8_t days) {
  s_heart_rate_days = days;
  audio_companion_send_watch_action_result(action_id, AudioCompanionWatchActionStatusDone, 0,
                                           "72/55/140,-1");
}

bool watch_actions_launch_app(const char *name, char *found, size_t found_size) {
  if (strcmp(name, "work") != 0) {
    return false;
  }
  snprintf(s_launched_app, sizeof(s_launched_app), "Workout");
  snprintf(found, found_size, "Workout");
  return true;
}

void watch_actions_find_watch(uint8_t seconds) {
  s_find_seconds = seconds;
}

bool watch_actions_health(uint8_t metric, uint8_t days, char *text, size_t text_size) {
  if (metric == AudioCompanionWatchHealthHeartRate) {
    // Background heart rate is off on this watch.
    snprintf(text, text_size, "%s", AUDIO_COMPANION_WATCH_HEALTH_HEART_RATE_OFF);
    return false;
  }
  if (metric != AudioCompanionWatchHealthSteps) {
    return false;
  }
  snprintf(text, text_size, "%s", days == 3 ? "8231,10422,-1" : "8231");
  return true;
}
#endif

void audio_companion_test_reset(void);
struct pbl_mutex *audio_companion_test_get_lock(void);
struct pbl_delayed_work *audio_companion_test_get_silence_probe_timer(void);
bool audio_companion_test_stream_reannounce_pending(void);
bool audio_companion_test_drain_timer_running(void);
struct pbl_delayed_work *audio_companion_test_get_drain_timer(void);
struct pbl_delayed_work *audio_companion_test_get_hold_timer(void);
struct pbl_delayed_work *audio_companion_test_get_catch_up_timer(void);

// The Info snapshot now carries the running firmware version; the host build has no metadata.
void version_get_major_minor_patch(unsigned int *major, unsigned int *minor,
                                   char const **patch_ptr) {
  if (major)
    *major = 4;
  if (minor)
    *minor = 36;
  if (patch_ptr)
    *patch_ptr = "0-test";
}
struct pbl_delayed_work *audio_companion_test_get_power_save_listen_timer(void);
struct pbl_delayed_work *audio_companion_test_get_capture_retry_timer(void);
void audio_companion_test_force_reboot_trace_capture(void);

//! Sixty-four, not thirty-two: a drain slice now sends up to twelve data batches under backlog,
//! and the silence tests build a backlog of hundreds of frames before they start asserting.
#define MAX_CAPTURED_NOTIFICATIONS      (64)
#define MAX_CAPTURED_NOTIFICATION_BYTES (512)

typedef struct {
  size_t length;
  uint8_t data[MAX_CAPTURED_NOTIFICATION_BYTES];
} CapturedNotification;

static CapturedNotification s_control_notifications[MAX_CAPTURED_NOTIFICATIONS];
static CapturedNotification s_data_notifications[MAX_CAPTURED_NOTIFICATIONS];
static uint32_t s_control_count;
static uint32_t s_data_count;
static uint16_t s_effective_mtu;
static bool s_notify_data_succeeds;
static bool s_notify_control_succeeds;
static enum pbl_bt_response_time_state s_response_time_state;
static uint16_t s_response_time_period_secs;

static bool s_pref_enabled;
static BatteryChargeState s_battery_state;
static uint32_t s_uptime_seconds;
//! Milliseconds past `s_uptime_seconds` on the monotonic tick clock, which counts in ms.
static uint32_t s_ticks_extra_ms;
static time_t s_rtc_time;
static uint16_t s_rtc_ms;
static bool s_pref_pause_stationary;
static bool s_pref_pause_low_power;
static bool s_pref_silence_suppression;
static uint8_t s_pref_silence_mode;

static AudioCompanionAuthEval s_auth_eval;
static bool s_auth_receiver_exists;
static bool s_auth_store_succeeds;
static bool s_auth_forget_called;
static uint8_t s_saved_marks[256];
static size_t s_saved_marks_length;
static bool s_save_marks_succeeds;
static char s_auth_name[AUDIO_COMPANION_MAX_RECEIVER_NAME_BYTES + 1];
static bool s_enable_prompted;
static bool s_consent_prompted;

static bool s_voice_speex_initialized;
static int16_t s_voice_frame_buffer[AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES];
static uint8_t s_encoded_counter;
static int s_encoded_length;
static uint32_t s_encoded_frames;

static bool s_mic_running;
static bool s_mic_start_succeeds;
static MicDataHandlerCB s_mic_handler;
static void *s_mic_context;
static int s_mic_channels;
static int s_mic_starts;

static uint32_t s_rand32_value;

// ---- Firmware dependency fakes ----

//! The real mic driver holds its own mutex while it calls the data handler, and the handler takes
//! the service lock. Entering the driver with the service lock already held is therefore a lock
//! order inversion: it deadlocked KernelBG mid-dispatch against whichever task was starting or
//! stopping capture, and the watch rebooted on the task watchdog ~7 s later. Assert the invariant
//! on every driver call so no future change can quietly reintroduce it.
static void prv_assert_service_lock_not_held(void) {
  const struct pbl_mutex *lock = audio_companion_test_get_lock();
  pbl_test_assert(!lock || !pbl_mutex_is_owner(lock));
}

bool pbl_bt_audio_companion_notify_data(const uint8_t *data, size_t length) {
  if (!s_notify_data_succeeds) {
    return false;
  }
  pbl_test_assert(s_data_count < MAX_CAPTURED_NOTIFICATIONS);
  pbl_test_assert(length <= MAX_CAPTURED_NOTIFICATION_BYTES);
  s_data_notifications[s_data_count].length = length;
  memcpy(s_data_notifications[s_data_count].data, data, length);
  s_data_count++;
  return true;
}

bool pbl_bt_audio_companion_notify_control(const uint8_t *data, size_t length) {
  if (!s_notify_control_succeeds) {
    return false;
  }
  pbl_test_assert(s_control_count < MAX_CAPTURED_NOTIFICATIONS);
  pbl_test_assert(length <= MAX_CAPTURED_NOTIFICATION_BYTES);
  s_control_notifications[s_control_count].length = length;
  memcpy(s_control_notifications[s_control_count].data, data, length);
  s_control_count++;
  return true;
}

// The music service records what the phone's audio system says; capture it here.
static int s_phone_audio_reports;
static bool s_phone_audio_last;

void music_set_phone_audio_report(bool playing) {
  s_phone_audio_reports++;
  s_phone_audio_last = playing;
}

uint16_t pbl_bt_audio_companion_get_effective_mtu(void) {
  return s_effective_mtu;
}

void pbl_bt_audio_companion_set_response_time(enum pbl_bt_response_time_state state,
                                              uint16_t max_period_secs) {
  // This call takes bt_lock, which the BT stack holds across HCI round trips and bonding flash
  // I/O. Holding the service lock across it makes s_lock a multi-second lock, and the drain timer
  // callback takes s_lock on the NewTimers task -- watchdogged itself, and the task behind every
  // timer. That is a watchdog reset, so pin the ordering here.
  prv_assert_service_lock_not_held();
  s_response_time_state = state;
  s_response_time_period_secs = max_period_secs;
}

static uint32_t s_presence_requests;

void audio_companion_presence_requested(void) {
  s_presence_requests++;
}

static struct pbl_wire_subscriber *s_battery_subscriber;

void pbl_wire_subscribe(struct pbl_wire_subscriber *subscriber) {
  if (subscriber->chan == &battery_state_chan) {
    s_battery_subscriber = subscriber;
  }
}

BatteryChargeState battery_get_charge_state(void) {
  return s_battery_state;
}

uint32_t time_get_uptime_seconds(void) {
  return s_uptime_seconds;
}

uint64_t pbl_uptime_ticks(void) {
  return ((uint64_t)s_uptime_seconds * 1000 + s_ticks_extra_ms) * PBL_TICK_HZ / 1000;
}

time_t pbl_realtime(void) {
  return s_rtc_time;
}

uint64_t pbl_realtime_ms(void) {
  return (uint64_t)pbl_realtime() * 1000 + s_rtc_ms;
}

uint32_t pbl_rand32(void) {
  return s_rand32_value++;
}

bool shell_prefs_get_audio_companion_enabled(void) {
  return s_pref_enabled;
}

void shell_prefs_set_audio_companion_enabled(bool enabled) {
  s_pref_enabled = enabled;
}

bool shell_prefs_get_audio_companion_pause_stationary_enabled(void) {
  return s_pref_pause_stationary;
}

void shell_prefs_set_audio_companion_pause_stationary_enabled(bool enabled) {
  s_pref_pause_stationary = enabled;
}

bool shell_prefs_get_audio_companion_pause_low_power_enabled(void) {
  return s_pref_pause_low_power;
}

void shell_prefs_set_audio_companion_pause_low_power_enabled(bool enabled) {
  s_pref_pause_low_power = enabled;
}

bool shell_prefs_get_audio_companion_silence_suppression_enabled(void) {
  return s_pref_silence_suppression;
}

void shell_prefs_set_audio_companion_silence_suppression_enabled(bool enabled) {
  s_pref_silence_suppression = enabled;
}

uint8_t shell_prefs_get_audio_companion_silence_mode(void) {
  return s_pref_silence_mode;
}

void shell_prefs_set_audio_companion_silence_mode(uint8_t mode) {
  s_pref_silence_mode = mode;
}

// Reboot-trace persistence + OS reboot reason are stubbed; the pure ring logic
// (reboot_trace.c) is linked in and exercised by test_audio_companion_reboot_trace.c.
static RebootReasonCode s_last_reboot_reason = RebootReasonCode_Unknown;
static RebootReason s_last_reboot_reason_full;
static AudioCompanionRebootTrace s_saved_reboot_trace;

RebootReasonCode reboot_reason_get_last_reboot_reason(void) {
  return s_last_reboot_reason;
}

void reboot_reason_get_last_reboot_reason_full(RebootReason *reason_out) {
  *reason_out = s_last_reboot_reason_full;
}

// Persist across simulated boots so consecutive-fault detection can actually be exercised.
void audio_companion_reboot_trace_load(AudioCompanionRebootTrace *trace) {
  if (audio_companion_reboot_trace_is_valid(&s_saved_reboot_trace)) {
    *trace = s_saved_reboot_trace;
  } else {
    audio_companion_reboot_trace_clear(trace);
  }
}

void audio_companion_reboot_trace_save(const AudioCompanionRebootTrace *trace) {
  s_saved_reboot_trace = *trace;
}

// The memory trial's switch, kept across simulated boots like the trace.
static AudioCompanionMemoryTrialRecord s_trial_record;
static bool s_trial_record_present;

bool audio_companion_memory_trial_storage_load(AudioCompanionMemoryTrialRecord *record_out) {
  if (!s_trial_record_present) {
    return false;
  }
  *record_out = s_trial_record;
  return true;
}

bool audio_companion_memory_trial_storage_save(const AudioCompanionMemoryTrialRecord *record) {
  s_trial_record = *record;
  s_trial_record_present = true;
  return true;
}

// Task watchdog channel map persisted by the boot that reset, and the SoC's reset cause.
static uint8_t s_wdt_channel_map[AUDIO_COMPANION_WDT_CHANNELS];
static bool s_wdt_channel_map_present;
static int s_wdt_channel_map_saves;

bool audio_companion_wdt_channel_map_load(uint8_t channel_tasks[AUDIO_COMPANION_WDT_CHANNELS]) {
  if (!s_wdt_channel_map_present) {
    memset(channel_tasks, AUDIO_COMPANION_WDT_CHANNEL_NONE, AUDIO_COMPANION_WDT_CHANNELS);
    return false;
  }
  memcpy(channel_tasks, s_wdt_channel_map, AUDIO_COMPANION_WDT_CHANNELS);
  return true;
}

void audio_companion_wdt_channel_map_save(
    const uint8_t channel_tasks[AUDIO_COMPANION_WDT_CHANNELS]) {
  memcpy(s_wdt_channel_map, channel_tasks, AUDIO_COMPANION_WDT_CHANNELS);
  s_wdt_channel_map_present = true;
  s_wdt_channel_map_saves++;
}

// The threads stand in for themselves: channel i watches the task stored at s_wdt_threads[i].
static PebbleTask s_wdt_threads[AUDIO_COMPANION_WDT_CHANNELS];

struct pbl_thread *pbl_task_wdt_get_thread(int channel_id) {
  if (channel_id < 0 || channel_id >= AUDIO_COMPANION_WDT_CHANNELS ||
      s_wdt_threads[channel_id] == PebbleTask_Unknown) {
    return NULL;
  }
  return (struct pbl_thread *)&s_wdt_threads[channel_id];
}

PebbleTask pebble_task_get_task_for_thread(const struct pbl_thread *thread) {
  return *(const PebbleTask *)thread;
}

void audio_companion_auth_init(void) {
}

bool audio_companion_auth_load_marks(void *data, size_t length) {
  if (!length || length != s_saved_marks_length)
    return false;
  memcpy(data, s_saved_marks, length);
  return true;
}

bool audio_companion_auth_save_marks(const void *data, size_t length) {
  if (!s_save_marks_succeeds || length > sizeof(s_saved_marks))
    return false;
  memcpy(s_saved_marks, data, length);
  s_saved_marks_length = length;
  return true;
}

bool audio_companion_auth_receiver_exists(void) {
  return s_auth_receiver_exists;
}

bool audio_companion_auth_get_receiver_name(char *buf, size_t buf_size) {
  if (!s_auth_receiver_exists || !buf || buf_size == 0) {
    return false;
  }
  strncpy(buf, s_auth_name, buf_size - 1);
  buf[buf_size - 1] = '\0';
  return true;
}

AudioCompanionAuthEval audio_companion_auth_evaluate(
    const uint8_t receiver_id[AUDIO_COMPANION_RECEIVER_ID_BYTES]) {
  return s_auth_eval;
}

bool audio_companion_auth_store_receiver(
    const uint8_t receiver_id[AUDIO_COMPANION_RECEIVER_ID_BYTES], const char *name) {
  if (!s_auth_store_succeeds) {
    return false;
  }
  s_auth_receiver_exists = true;
  strncpy(s_auth_name, name, sizeof(s_auth_name) - 1);
  s_auth_name[sizeof(s_auth_name) - 1] = '\0';
  return true;
}

void audio_companion_auth_forget_receiver(void) {
  s_auth_forget_called = true;
  s_auth_receiver_exists = false;
  memset(s_auth_name, 0, sizeof(s_auth_name));
}

bool voice_speex_init(void) {
  s_voice_speex_initialized = true;
  return true;
}

void voice_speex_deinit(void) {
  s_voice_speex_initialized = false;
}

bool voice_speex_is_initialized(void) {
  return s_voice_speex_initialized;
}

int voice_speex_get_frame_size(void) {
  return AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES;
}

int16_t *voice_speex_get_frame_buffer(void) {
  return s_voice_frame_buffer;
}

//! What each encoder was last given, so a test can tell the microphones apart.
static int16_t s_first_mic_sample;

int voice_speex_encode_frame(int16_t *samples, uint8_t *encoded_data, size_t max_encoded_size) {
  s_first_mic_sample = samples[AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES - 1];
  pbl_test_assert(max_encoded_size >= (size_t)s_encoded_length);
  memset(encoded_data, 0, s_encoded_length);
  encoded_data[0] = 0x53;
  encoded_data[1] = 0x50;
  encoded_data[2] = 0x58;
  encoded_data[3] = s_encoded_counter++;
  // s_encoded_counter doubles as a payload byte and wraps at 256, which is fewer frames than
  // arming the silence detector legitimately takes. Count separately for the tests that need to
  // know exactly how many frames survived the detector.
  s_encoded_frames++;
  return s_encoded_length;
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
static bool s_second_encoder_exists;
static bool s_second_encoder_fits = true;
static uint32_t s_second_encoded_frames;
static int16_t s_second_mic_sample;
static bool s_mic_behind;
static bool s_second_missing;
static void (*s_on_mic_stop)(void);

bool voice_speex_second_init(void) {
  s_second_encoder_exists = s_second_encoder_exists || s_second_encoder_fits;
  return s_second_encoder_exists;
}

void voice_speex_second_deinit(void) {
  s_second_encoder_exists = false;
}

int voice_speex_second_encode_frame(int16_t *samples, uint8_t *encoded_data,
                                    size_t max_encoded_size) {
  pbl_test_assert(s_second_encoder_exists);
  pbl_test_assert(max_encoded_size >= (size_t)s_encoded_length);
  s_second_mic_sample = samples[AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES - 1];
  memset(encoded_data, 0x2a, s_encoded_length);
  s_second_encoded_frames++;
  return s_encoded_length;
}

bool mic_source_is_behind(void) {
  return s_mic_behind;
}

bool mic_source_second_missing(void) {
  return s_second_missing;
}
#endif

bool mic_source_start(MicDataHandlerCB data_handler, void *context, int16_t *audio_buffer,
                      size_t audio_buffer_len) {
  prv_assert_service_lock_not_held();
  if (!s_mic_start_succeeds || s_mic_running) {
    return false;
  }
  pbl_test_assert_eq(audio_buffer_len, AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES);
  s_mic_handler = data_handler;
  s_mic_context = context;
  s_mic_running = true;
  s_mic_channels = 1;
  s_mic_starts++;
  return true;
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
void dual_mic_test_reset(void);
struct pbl_delayed_work *dual_mic_test_get_send_timer(void);

static const struct pbl_audio s_fake_mic;
const struct pbl_audio *const MIC = &s_fake_mic;

int pbl_audio_get_caps(const struct pbl_audio *audio, enum pbl_audio_dir dir,
                       struct pbl_audio_caps *caps) {
  *caps = (struct pbl_audio_caps){.max_channels = 2, .gain_default_mdb = 30000};
  return 0;
}
#endif

#if defined(CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC) || \
    defined(CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST)
static int16_t *s_dual_mic_buffer;
static size_t s_dual_mic_buffer_len;
static bool s_mic_both_start_succeeds = true;

bool mic_source_start_channels(MicDataHandlerCB handler, void *context, int16_t *buffer,
                               size_t buffer_len, uint8_t channels) {
  prv_assert_service_lock_not_held();
  pbl_test_assert_eq(channels, 2);
  if (!s_mic_start_succeeds || !s_mic_both_start_succeeds || s_mic_running) {
    return false;
  }
  s_mic_handler = handler;
  s_mic_context = context;
  s_dual_mic_buffer = buffer;
  s_dual_mic_buffer_len = buffer_len;
  s_mic_running = true;
  s_mic_channels = 2;
  s_mic_starts++;
  return true;
}
#endif

static struct mic_source_drop_stats s_mic_drop_stats;
static uint32_t s_lost_before_frame;

uint32_t mic_source_lost_before_frame(void) {
  return s_lost_before_frame;
}

void mic_source_get_drop_stats(struct mic_source_drop_stats *stats) {
  *stats = s_mic_drop_stats;
}

void mic_source_stop(void) {
  prv_assert_service_lock_not_held();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
  if (s_on_mic_stop) {
    s_on_mic_stop();
  }
#endif
  s_mic_running = false;
}

// ---- Test helpers ----

static void prv_build_auth_request(uint8_t *buf, size_t *length_out, uint8_t token) {
  const char *name = "Audio App";
  AudioCompanionAuthRequestHeader header = {
    .msg_id = AudioCompanionCtrlMsgIdAuthRequest,
    .proto_version = AUDIO_COMPANION_PROTOCOL_VERSION,
    .request_token = token,
    .name_len = strlen(name),
  };
  for (uint8_t i = 0; i < AUDIO_COMPANION_RECEIVER_ID_BYTES; i++) {
    header.receiver_id[i] = i;
  }
  memcpy(buf, &header, sizeof(header));
  memcpy(buf + sizeof(header), name, header.name_len);
  *length_out = sizeof(header) + header.name_len;
}

static void prv_build_checkpoint(uint8_t *buf, size_t *length_out, uint8_t token,
                                 uint32_t stream_id, uint32_t sequence) {
  const AudioCompanionCheckpointMsg checkpoint = {
    .msg_id = AudioCompanionCtrlMsgIdCheckpoint,
    .request_token = token,
    .stream_id = stream_id,
    .highest_contiguous_sequence_persisted = sequence,
    .persisted_sample_index = (uint64_t)(sequence + 1) * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES,
  };
  memcpy(buf, &checkpoint, sizeof(checkpoint));
  *length_out = sizeof(checkpoint);
}

static void prv_build_pause(uint8_t *buf, size_t *length_out, uint8_t token, uint8_t reason) {
  const AudioCompanionPauseRequestMsg pause = {
    .msg_id = AudioCompanionCtrlMsgIdPauseRequest,
    .request_token = token,
    .reason = reason,
  };
  memcpy(buf, &pause, sizeof(pause));
  *length_out = sizeof(pause);
}

static void prv_build_resume(uint8_t *buf, size_t *length_out, uint8_t token) {
  const AudioCompanionResumeRequestMsg resume = {
    .msg_id = AudioCompanionCtrlMsgIdResumeRequest,
    .request_token = token,
  };
  memcpy(buf, &resume, sizeof(resume));
  *length_out = sizeof(resume);
}

static void prv_build_enable_request(uint8_t *buf, size_t *length_out, uint8_t token) {
  const AudioCompanionEnableRequestMsg request = {
    .msg_id = AudioCompanionCtrlMsgIdEnableRequest,
    .request_token = token,
  };
  memcpy(buf, &request, sizeof(request));
  *length_out = sizeof(request);
}

static void prv_enable_handler(void) {
  s_enable_prompted = true;
}

static void prv_consent_handler(const char *name) {
  s_consent_prompted = true;
}

static void prv_build_receiver_health(uint8_t *buf, size_t *length_out, uint8_t token) {
  const AudioCompanionReceiverHealthMsg health = {
    .msg_id = AudioCompanionCtrlMsgIdReceiverHealth,
    .request_token = token,
  };
  memcpy(buf, &health, sizeof(health));
  *length_out = sizeof(health);
}

static void prv_send_control(const uint8_t *buf, size_t length) {
  audio_companion_handle_control_write(buf, length);
  fake_system_task_callbacks_invoke_pending();
}

static void prv_subscribe(bool data, bool control) {
  audio_companion_handle_subscription_change(data, control);
  fake_system_task_callbacks_invoke_pending();
}

//! The receiver's idle keepalive, which is what answers a suppressed-silence probe.
static void prv_send_receiver_health(uint8_t token) {
  uint8_t buf[sizeof(AudioCompanionReceiverHealthMsg)];
  size_t length = 0;
  prv_build_receiver_health(buf, &length, token);
  prv_send_control(buf, length);
}

static void prv_authenticate(void) {
  uint8_t buf[64];
  size_t length = 0;
  prv_build_auth_request(buf, &length, 0x21);
  prv_send_control(buf, length);
}

static void prv_feed_frame_with_sample(int16_t sample) {
  pbl_test_assert(s_mic_handler);
  for (size_t i = 0; i < AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES; i++) {
    s_voice_frame_buffer[i] = sample;
  }
  s_mic_handler(s_voice_frame_buffer, AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES, s_mic_context);
}

static void prv_feed_frame(void) {
  prv_feed_frame_with_sample(500);
}

static void prv_feed_frames(uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    prv_feed_frame();
  }
  fake_system_task_callbacks_invoke_pending();
}

static void prv_feed_silence_frames(uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    prv_feed_frame_with_sample(0);
  }
  fake_system_task_callbacks_invoke_pending();
}

//! Quiet as it passes on a watch, each slice sent before the next is recorded. Fed in one go it
//! would be a backlog, which asks for the fast link.
static void prv_feed_silence_as_recorded(uint32_t count) {
  while (count > 0) {
    const uint32_t slice = PBL_MIN(count, 20);
    prv_feed_silence_frames(slice);
    count -= slice;
  }
}

// ---- Silence-detector harness ----
//
// The old silence tests fed literal amplitudes of 0 and 500 and asserted only that *something*
// happened, so they would have passed with the enter threshold set to 1 and with an arming window
// of any length -- including the one that could never complete on a real wrist. Everything below
// drives the detector with levels and frame counts chosen against the shipped constants, so a
// wrong threshold, a wrong window length or a clipped resume makes a test fail rather than pass
// more quietly.
//
// Mirrored deliberately from audio_companion.c: if a constant there changes, these fail and the
// change has to be justified.
#define TEST_LIGHT_QUIET_THRESHOLD       (8)
#define TEST_LIGHT_RESUME_THRESHOLD      (6)
#define TEST_LIGHT_WINDOW_FRAMES         (1000) // 20,000 ms / 20 ms
#define TEST_LIGHT_REARM_FRAMES          (100)  // 2,000 ms / 20 ms
#define TEST_LIGHT_MAX_LOUD_IN_WINDOW    (20)   // 1000 - (1000 * 980 / 1000)
#define TEST_BALANCED_QUIET_THRESHOLD    (10)
#define TEST_BALANCED_RESUME_THRESHOLD   (8)
#define TEST_BALANCED_WINDOW_FRAMES      (750) // 15,000 ms / 20 ms
#define TEST_AGGRESSIVE_QUIET_THRESHOLD  (12)
#define TEST_AGGRESSIVE_RESUME_THRESHOLD (10)
#define TEST_AGGRESSIVE_WINDOW_FRAMES    (250) // 5,000 ms / 20 ms
#define TEST_30_SECONDS_OF_FRAMES        (1500)
//! Frames the capture path lets accumulate before it asks for a drain slice ahead of the timer
//! (DRAIN_PUSH_THRESHOLD_FRAMES). Feeding exactly this many is how a test forces one drain.
#define TEST_DRAIN_PUSH_FRAMES (20)
//! Comfortably below every mode's resume threshold, so it is quiet at any level.
// Below every mode's RESUME threshold (6/8/10), not merely below the quiet ones: a fixture at or
// above resume would re-open the stream on the first frame after it suppressed.
#define TEST_QUIET_LEVEL (2)
//! Frames the power-save mute verdict must hear before it is allowed to conclude anything.
#define TEST_POWER_SAVE_LISTEN_MIN_FRAMES (250)

//! A frame whose high-passed mean absolute level is `amplitude`, alternating in sign every sample.
//!
//! Alternating at Nyquist is deliberate: the detector high-passes before it measures, so a DC or
//! very-low-frequency test signal would be attenuated to nothing and every threshold assertion
//! below would be measuring the filter rather than the rule. At Nyquist the one-pole blocker is
//! essentially transparent, so `amplitude` in and `amplitude` out.
static void prv_feed_frame_at_level(uint32_t amplitude) {
  pbl_test_assert(s_mic_handler);
  for (size_t i = 0; i < AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES; i++) {
    s_voice_frame_buffer[i] = (i & 1) ? -(int16_t)amplitude : (int16_t)amplitude;
  }
  s_mic_handler(s_voice_frame_buffer, AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES, s_mic_context);
}

static void prv_feed_frames_at_level(uint32_t amplitude, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    prv_feed_frame_at_level(amplitude);
  }
  fake_system_task_callbacks_invoke_pending();
}

//! A quiet room with one short transient in it: `burst_samples` at `burst`, the rest at `floor`.
//! A door, a chair, a knock against a desk. This is what a real 20 ms frame of "silence" looks
//! like, and the reason a peak-based rule can never suppress anything on a wrist.
static void prv_feed_frame_with_transient(uint32_t floor_level, uint32_t burst,
                                          size_t burst_samples) {
  pbl_test_assert(s_mic_handler);
  pbl_test_assert(burst_samples <= AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES);
  for (size_t i = 0; i < AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES; i++) {
    const uint32_t level = (i < burst_samples) ? burst : floor_level;
    s_voice_frame_buffer[i] = (i & 1) ? -(int16_t)level : (int16_t)level;
  }
  s_mic_handler(s_voice_frame_buffer, AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES, s_mic_context);
}

//! Empty the spool the way the repeating 400 ms drain timer does on a real watch, until it stands
//! itself down and hands the receiver-liveness job to the silence probe.
//!
//! Arming the detector now legitimately takes a thousand frames, which is more than one drain
//! callback's burst cap can send and more notifications than the capture buffer holds -- hence the
//! discard as we go. Returns the armed probe timer, or TIMER_INVALID_ID.
static TimerID prv_drain_until_silence_probe_armed(void) {
  for (int i = 0; i < 64; i++) {
    const TimerID probe = audio_companion_test_get_silence_probe_timer();
    if (probe != TIMER_INVALID_ID && stub_new_timer_is_scheduled(probe)) {
      return probe;
    }
    s_data_count = 0;
    stub_new_timer_invoke(1);
    fake_system_task_callbacks_invoke_pending();
  }
  return TIMER_INVALID_ID;
}

static AudioCompanionDiagnostics prv_diag(void) {
  AudioCompanionDiagnostics diag;
  audio_companion_get_diagnostics(&diag);
  return diag;
}

static void prv_start_capture_with_mode(AudioCompanionSilenceMode mode) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(mode);
  prv_subscribe(true, true);
  prv_authenticate();
  s_encoded_frames = 0;
  s_data_count = 0;
}

//! The most recent gap record of a given reason, so a test can assert on the run it just ended
//! rather than on whichever gap happened to be captured first.
static bool prv_last_gap_with_reason(uint8_t reason, AudioCompanionStreamGapMsg *out) {
  bool found = false;
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].length < sizeof(AudioCompanionStreamGapMsg) ||
        s_data_notifications[i].data[0] != AudioCompanionDataMsgIdStreamGap) {
      continue;
    }
    AudioCompanionStreamGapMsg msg;
    memcpy(&msg, s_data_notifications[i].data, sizeof(msg));
    if (msg.reason == reason) {
      *out = msg;
      found = true;
    }
  }
  return found;
}

static const CapturedNotification *prv_find_data_msg(uint8_t msg_id) {
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].length > 0 && s_data_notifications[i].data[0] == msg_id) {
      return &s_data_notifications[i];
    }
  }
  return NULL;
}

static const CapturedNotification *prv_last_control_msg(uint8_t msg_id) {
  for (int32_t i = (int32_t)s_control_count - 1; i >= 0; i--) {
    if (s_control_notifications[i].length > 0 && s_control_notifications[i].data[0] == msg_id) {
      return &s_control_notifications[i];
    }
  }
  return NULL;
}

static uint32_t prv_current_stream_id(void) {
  const CapturedNotification *start = prv_find_data_msg(AudioCompanionDataMsgIdStreamStart);
  pbl_test_assert(start);
  AudioCompanionStreamStartMsg msg;
  memcpy(&msg, start->data, sizeof(msg));
  return msg.stream_id;
}

PBL_TEST_SETUP(audio_companion) {
  s_control_count = 0;
  s_data_count = 0;
  s_effective_mtu = 256;
  s_notify_data_succeeds = true;
  s_notify_control_succeeds = true;
  s_response_time_state = PBL_BT_RESPONSE_TIME_MAX;
  s_response_time_period_secs = 0;
  s_presence_requests = 0;
  s_pref_enabled = false;
  s_battery_state = (BatteryChargeState){.charge_percent = 80};
  s_uptime_seconds = 100;
  s_ticks_extra_ms = 0;
  s_rtc_time = 1000;
  s_rtc_ms = 123;
  s_pref_pause_stationary = true;
  s_pref_pause_low_power = true;
  s_pref_silence_suppression = false;
  s_pref_silence_mode = AudioCompanionSilenceModeOff;
  s_auth_eval = AudioCompanionAuthEvalMatch;
  s_auth_receiver_exists = true;
  s_auth_store_succeeds = true;
  s_auth_forget_called = false;
  s_saved_marks_length = 0;
  s_save_marks_succeeds = true;
  strcpy(s_auth_name, "Audio App");
  s_enable_prompted = false;
  s_consent_prompted = false;
  s_voice_speex_initialized = false;
  s_encoded_counter = 0;
  s_encoded_length = 4;
  s_encoded_frames = 0;
  s_mic_running = false;
  s_mic_start_succeeds = true;
  s_mic_channels = 0;
  s_mic_starts = 0;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
  s_second_encoder_exists = false;
  s_second_encoder_fits = true;
  s_second_encoded_frames = 0;
  s_mic_behind = false;
  s_second_missing = false;
  s_on_mic_stop = NULL;
  s_mic_both_start_succeeds = true;
#endif
  s_mic_handler = NULL;
  s_mic_context = NULL;
  s_rand32_value = 0x12345678;
  s_last_reboot_reason = RebootReasonCode_Unknown;
  memset(&s_last_reboot_reason_full, 0, sizeof(s_last_reboot_reason_full));
  memset(&s_saved_reboot_trace, 0, sizeof(s_saved_reboot_trace));
  // The boot that reset registered NewTimers, KernelBG, PULSE and KernelMain, in that order.
  memset(s_wdt_channel_map, AUDIO_COMPANION_WDT_CHANNEL_NONE, sizeof(s_wdt_channel_map));
  s_wdt_channel_map[0] = PebbleTask_SysWorkqHigh;
  s_wdt_channel_map[1] = PebbleTask_SysWorkq;
  s_wdt_channel_map[2] = 8; // Historical PULSE ID; excluded from the 8-bit task masks.
  s_wdt_channel_map[3] = PebbleTask_Main;
  s_wdt_channel_map_present = true;
  s_wdt_channel_map_saves = 0;
  for (size_t i = 0; i < AUDIO_COMPANION_WDT_CHANNELS; i++) {
    s_wdt_threads[i] = PebbleTask_Unknown;
  }
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  s_trial_record_present = false;
  s_mic_drop_stats = (struct mic_source_drop_stats){0};
  s_lost_before_frame = 0;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  audio_companion_memory_trial_test_reset();
#endif
  memset(&s_fake_ram_state, 0, sizeof(s_fake_ram_state));
  fake_ram_set_get_result(0);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  s_launcher_callback_count = 0;
  s_alarm_succeeds = true;
  s_alarm_hour = -1;
  s_alarm_minute = -1;
  s_music_command = 0;
  s_music_connected = true;
  s_quiet_time_on = false;
  s_quiet_time_calls = 0;
  s_launched_app[0] = '\0';
  s_find_seconds = 0;
#endif
  audio_companion_test_reset();
  mic_manager_init();
  audio_companion_init();
}

PBL_TEST_TEARDOWN(audio_companion) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
  dual_mic_test_reset();
#endif
  audio_companion_test_reset();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  audio_companion_memory_trial_test_reset();
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  fake_system_task_callbacks_invoke_pending();
  prv_run_launcher_callbacks(); // frees what queued work owns
#endif
  fake_system_task_callbacks_cleanup();
  stub_new_timer_cleanup();
  fake_mutex_reset(false);
  fake_pbl_malloc_check_net_allocs();
  fake_pbl_malloc_clear_tracking();
  // The spool and the trial each gave back every use of the external RAM they took.
  pbl_test_assert_eq(s_fake_ram_state.users, 0);
}

static bool s_phone_focus;
void do_not_disturb_set_phone_focus(bool enabled) {
  s_phone_focus = enabled;
}

PBL_TEST(audio_companion, phone_focus_authorized_connection_only) {
  s_phone_focus = false;
  const uint8_t on[] = {AudioCompanionCtrlMsgIdPhoneFocusState, 0x65, 1};
  const uint8_t off[] = {AudioCompanionCtrlMsgIdPhoneFocusState, 0x66, 0};
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_send_control(on, sizeof(on));
  pbl_test_assert(!s_phone_focus);
  pbl_test_assert(prv_last_control_msg(AudioCompanionCtrlMsgIdError));
  prv_authenticate();
  prv_send_control(on, sizeof(on));
  pbl_test_assert(s_phone_focus);
  const CapturedNotification *ack = prv_last_control_msg(AudioCompanionCtrlMsgIdAck);
  pbl_test_assert(ack && ack->data[1] == 0x65 && ack->data[2] == AudioCompanionAckStatusOk);
  prv_send_control(off, sizeof(off));
  pbl_test_assert(!s_phone_focus);
  prv_send_control(on, sizeof(on));
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_phone_focus);
}

static void prv_send_phone_media_state(uint8_t token, uint8_t flags) {
  const AudioCompanionPhoneMediaStateMsg msg = {
    .msg_id = AudioCompanionCtrlMsgIdPhoneMediaState,
    .request_token = token,
    .flags = flags,
  };
  prv_send_control((const uint8_t *)&msg, sizeof(msg));
}

PBL_TEST(audio_companion, phone_media_state_reaches_the_music_service) {
  s_phone_audio_reports = 0;
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();

  prv_send_phone_media_state(0x61, AUDIO_COMPANION_PHONE_MEDIA_CHECKED);
  pbl_test_assert_eq(s_phone_audio_reports, 1);
  pbl_test_assert(!s_phone_audio_last);
  const CapturedNotification *ack = prv_last_control_msg(AudioCompanionCtrlMsgIdAck);
  pbl_test_assert(ack);
  AudioCompanionAckMsg ack_msg;
  memcpy(&ack_msg, ack->data, sizeof(ack_msg));
  pbl_test_assert_eq(ack_msg.request_token, 0x61);
  pbl_test_assert_eq(ack_msg.status, AudioCompanionAckStatusOk);

  prv_send_phone_media_state(0x62, AUDIO_COMPANION_PHONE_MEDIA_CHECKED |
                                       AUDIO_COMPANION_PHONE_MEDIA_OTHER_AUDIO |
                                       AUDIO_COMPANION_PHONE_MEDIA_PRIMARY_AUDIO);
  pbl_test_assert_eq(s_phone_audio_reports, 2);
  pbl_test_assert(s_phone_audio_last);

  // A phone that could not check says nothing about playback.
  prv_send_phone_media_state(0x63, 0);
  pbl_test_assert_eq(s_phone_audio_reports, 2);
}

PBL_TEST(audio_companion, phone_media_state_requires_authorization) {
  s_phone_audio_reports = 0;
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_send_phone_media_state(0x64, AUDIO_COMPANION_PHONE_MEDIA_CHECKED);
  pbl_test_assert_eq(s_phone_audio_reports, 0);
  pbl_test_assert(prv_last_control_msg(AudioCompanionCtrlMsgIdError));
}

PBL_TEST(audio_companion, phone_media_query_only_reaches_a_listening_receiver) {
  audio_companion_set_enabled(true);
  pbl_test_assert(!audio_companion_query_phone_media());
  prv_subscribe(true, true);
  pbl_test_assert(!audio_companion_query_phone_media());

  prv_authenticate();
  const int before = s_control_count;
  pbl_test_assert(audio_companion_query_phone_media());
  pbl_test_assert_eq(s_control_count, before + 1);
  const CapturedNotification *query = prv_last_control_msg(AudioCompanionCtrlMsgIdPhoneMediaQuery);
  pbl_test_assert(query);
  pbl_test_assert_eq(query->length, 1);
}

static AudioCompanionMomentMarkMsg prv_last_moment(void) {
  const CapturedNotification *sent = prv_last_control_msg(AudioCompanionCtrlMsgIdMomentMark);
  pbl_test_assert(sent);
  pbl_test_assert_eq(sent->length, sizeof(AudioCompanionMomentMarkMsg));
  AudioCompanionMomentMarkMsg msg;
  memcpy(&msg, sent->data, sizeof(msg));
  return msg;
}

PBL_TEST(audio_companion, a_marked_moment_is_on_the_recordings_clock) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(50);

  pbl_test_assert_eq(audio_companion_mark_moment(), AudioCompanionMarkRecorded);
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionMomentMarkMsg first = prv_last_moment();
  pbl_test_assert_eq(first.mark_id, 1);
  pbl_test_assert(first.flags & AUDIO_COMPANION_MOMENT_FLAG_RECORDING);
  pbl_test_assert_eq(first.stream_id, prv_current_stream_id());
  pbl_test_assert_eq(first.wall_ms, 1000 * 1000 + 123);

  // Ten frames later, ten frames further along the stream.
  prv_feed_frames(10);
  audio_companion_mark_moment();
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionMomentMarkMsg second = prv_last_moment();
  pbl_test_assert_eq(second.mark_id, 2);
  pbl_test_assert_eq(second.sample_index - first.sample_index,
                     10 * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES);
}

PBL_TEST(audio_companion, a_moment_marked_while_the_phone_is_away_waits_for_it) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  s_control_count = 0;

  audio_companion_mark_moment();
  audio_companion_mark_moment();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!prv_last_control_msg(AudioCompanionCtrlMsgIdMomentMark));

  // Back: both go, oldest first; another subscription does not immediately flood duplicates.
  prv_subscribe(true, true);
  prv_authenticate();
  fake_system_task_callbacks_invoke_pending();
  int marks = 0;
  uint8_t ids[2] = {0};
  for (uint32_t i = 0; i < s_control_count; i++) {
    if (s_control_notifications[i].data[0] == AudioCompanionCtrlMsgIdMomentMark && marks < 2) {
      ids[marks++] =
          ((const AudioCompanionMomentMarkMsg *)s_control_notifications[i].data)->mark_id;
    }
  }
  pbl_test_assert_eq(marks, 2);
  pbl_test_assert_eq(ids[0], 1);
  pbl_test_assert_eq(ids[1], 2);
  s_control_count = 0;
  prv_subscribe(true, true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!prv_last_control_msg(AudioCompanionCtrlMsgIdMomentMark));
}

PBL_TEST(audio_companion, an_unreceipted_mark_retries_without_a_reconnect) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  audio_companion_mark_moment();
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionMomentMarkMsg original = prv_last_moment();
  s_control_count = 0;
  s_uptime_seconds += 31;
  const AudioCompanionReceiverHealthMsg health = {
    .msg_id = AudioCompanionCtrlMsgIdReceiverHealth,
    .request_token = 19,
  };
  audio_companion_handle_control_write((const uint8_t *)&health, sizeof(health));
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionMomentMarkMsg retry = prv_last_moment();
  pbl_test_assert_eq(original.mark_id, retry.mark_id);
  pbl_test_assert(original.wall_ms == retry.wall_ms);
}

PBL_TEST(audio_companion, a_refused_mark_is_kept_for_the_next_try) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  s_notify_control_succeeds = false;
  audio_companion_mark_moment();
  fake_system_task_callbacks_invoke_pending();
  s_notify_control_succeeds = true;
  s_control_count = 0;
  prv_subscribe(true, true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_last_moment().mark_id, 1);
}

PBL_TEST(audio_companion, nothing_is_marked_without_a_receiver) {
  s_auth_receiver_exists = false;
  audio_companion_set_enabled(true);
  pbl_test_assert_eq(audio_companion_mark_moment(), AudioCompanionMarkNoReceiver);
}

PBL_TEST(audio_companion, marks_are_kept_until_the_phone_confirms_the_exact_one) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  for (int i = 0; i < 8; i++) {
    pbl_test_assert_eq(audio_companion_mark_moment(), AudioCompanionMarkRecorded);
  }
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionMomentMarkMsg last = prv_last_moment();
  pbl_test_assert_eq(audio_companion_mark_moment(), AudioCompanionMarkQueueFull);
  AudioCompanionMomentSavedMsg receipt = {
    .msg_id = AudioCompanionCtrlMsgIdMomentSaved,
    .request_token = 42,
    .mark_id = last.mark_id,
    .wall_ms = last.wall_ms + 1,
  };
  audio_companion_handle_control_write((const uint8_t *)&receipt, sizeof(receipt));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_mark_moment(), AudioCompanionMarkQueueFull);
  receipt.wall_ms = last.wall_ms;
  s_save_marks_succeeds = false;
  audio_companion_handle_control_write((const uint8_t *)&receipt, sizeof(receipt));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_mark_moment(), AudioCompanionMarkQueueFull);
  s_save_marks_succeeds = true;
  audio_companion_handle_control_write((const uint8_t *)&receipt, sizeof(receipt));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_mark_moment(), AudioCompanionMarkRecorded);
}

PBL_TEST(audio_companion, a_mark_is_not_confirmed_when_flash_refuses_it) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  s_save_marks_succeeds = false;
  pbl_test_assert_eq(audio_companion_mark_moment(), AudioCompanionMarkSaveFailed);
  s_save_marks_succeeds = true;
  pbl_test_assert_eq(audio_companion_mark_moment(), AudioCompanionMarkRecorded);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_last_moment().mark_id, 1);
}

PBL_TEST(audio_companion, unconfirmed_marks_survive_service_restart) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  audio_companion_mark_moment();
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionMomentMarkMsg saved = prv_last_moment();
  audio_companion_test_reset();
  audio_companion_init();
  audio_companion_set_enabled(true);
  s_control_count = 0;
  prv_subscribe(true, true);
  prv_authenticate();
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionMomentMarkMsg replayed = prv_last_moment();
  pbl_test_assert_eq(saved.mark_id, replayed.mark_id);
  pbl_test_assert(saved.wall_ms == replayed.wall_ms);
}

PBL_TEST(audio_companion, denies_auth_while_disabled) {
  prv_subscribe(true, true);
  prv_authenticate();

  const CapturedNotification *auth = prv_last_control_msg(AudioCompanionCtrlMsgIdAuthResult);
  pbl_test_assert(auth);
  AudioCompanionAuthResultMsg msg;
  memcpy(&msg, auth->data, sizeof(msg));
  pbl_test_assert_eq(msg.status, AudioCompanionAuthStatusDeniedDisabled);
  pbl_test_assert_eq(s_data_count, 0);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateDisabled);
}

PBL_TEST(audio_companion, enable_request_prompts_and_persists_pref) {
  audio_companion_set_enable_handler(prv_enable_handler);
  prv_subscribe(false, true);

  uint8_t buf[sizeof(AudioCompanionEnableRequestMsg)];
  size_t length = 0;
  prv_build_enable_request(buf, &length, 0x2D);
  prv_send_control(buf, length);
  pbl_test_assert(s_enable_prompted);
  pbl_test_assert(!audio_companion_is_enabled());

  audio_companion_handle_enable_response(true);
  pbl_test_assert(audio_companion_is_enabled());
  pbl_test_assert(s_pref_enabled);

  const CapturedNotification *ack = prv_last_control_msg(AudioCompanionCtrlMsgIdAck);
  pbl_test_assert(ack);
  AudioCompanionAckMsg ack_msg;
  memcpy(&ack_msg, ack->data, sizeof(ack_msg));
  pbl_test_assert_eq(ack_msg.request_token, 0x2D);
  pbl_test_assert_eq(ack_msg.status, AudioCompanionAckStatusOk);
}

PBL_TEST(audio_companion, streams_only_after_authorized_session) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  pbl_test_assert_eq(s_data_count, 0);

  prv_authenticate();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);

  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);

  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamStart));
  const CapturedNotification *data = prv_find_data_msg(AudioCompanionDataMsgIdStreamData);
  pbl_test_assert(data);
  AudioCompanionStreamDataHeader header;
  memcpy(&header, data->data, sizeof(header));
  pbl_test_assert_eq(header.first_sequence, 0);
  // The fake encoder's 4-byte frames all fit one notification, so the first batch carries
  // everything the push threshold let accumulate.
  pbl_test_assert_eq(header.frame_count, TEST_DRAIN_PUSH_FRAMES);
}

PBL_TEST(audio_companion, drain_callbacks_coalesce) {
  // EventQueueFull mitigation: the audio path posts a drain on every push threshold and every
  // drain-timer tick. Those posts must coalesce so a burst of frames can never pile drain
  // callbacks onto the shared, finite system-task queue (which the OS reboots on when full).
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  fake_system_task_callbacks_invoke_pending();

  // Feed many frames WITHOUT servicing the system task in between (worst case: KernelBG stalled).
  for (uint32_t i = 0; i < 64; i++) {
    prv_feed_frame();
  }
  // No matter how many frames crossed the push threshold, at most one drain callback is queued.
  pbl_test_assert(fake_system_task_count_callbacks() <= 1);

  fake_system_task_callbacks_invoke_pending();
  // After servicing, the data still flowed through.
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamData));
}

PBL_TEST(audio_companion, checkpoint_trims_durable_frames) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);

  uint8_t buf[sizeof(AudioCompanionCheckpointMsg)];
  size_t length = 0;
  prv_build_checkpoint(buf, &length, 0x22, prv_current_stream_id(), TEST_DRAIN_PUSH_FRAMES - 1);
  prv_send_control(buf, length);

  const CapturedNotification *ack = prv_last_control_msg(AudioCompanionCtrlMsgIdAck);
  pbl_test_assert(ack);
  AudioCompanionAckMsg ack_msg;
  memcpy(&ack_msg, ack->data, sizeof(ack_msg));
  pbl_test_assert_eq(ack_msg.request_token, 0x22);
  pbl_test_assert_eq(ack_msg.status, AudioCompanionAckStatusOk);

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.frames_queued, 0);
}

//! Runs one drain slice and returns how many STREAM_DATA notifications it emitted. A backlog
//! keeps every fed frame over the push threshold, so feeding one frame posts the next drain.
static uint32_t prv_run_drain_slice(void) {
  s_data_count = 0;
  prv_feed_frame();
  fake_system_task_callbacks_invoke_pending();
  uint32_t batches = 0;
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].data[0] == AudioCompanionDataMsgIdStreamData) {
      batches++;
    }
  }
  return batches;
}

//! A backlog must be allowed to catch up faster than the steady-state slice, or a watch that fell
//! behind never recovers. The widening is additive and only while the transport takes everything
//! offered, so the link is probed rather than flooded.
PBL_TEST(audio_companion, drain_burst_widens_under_backlog) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  // Build a deep backlog with the transport refusing everything.
  // Deep enough that the ramp reaches its ceiling with a real backlog still behind it: the
  // slices below consume 6+8+10+12+12+12 batches of 32 frames.
  s_notify_data_succeeds = false;
  for (uint32_t i = 0; i < 6000; i++) {
    prv_feed_frame();
  }
  fake_system_task_callbacks_invoke_pending();
  s_notify_data_succeeds = true;

  // Slice 1 also carries STREAM_START; the data batches still obey the base burst.
  pbl_test_assert_eq(prv_run_drain_slice(), 6);
  pbl_test_assert_eq(prv_run_drain_slice(), 8);
  pbl_test_assert_eq(prv_run_drain_slice(), 10);
  pbl_test_assert_eq(prv_run_drain_slice(), 12);
  pbl_test_assert_eq(prv_run_drain_slice(), 12); // ceiling holds
  pbl_test_assert_eq(prv_run_drain_slice(), 12);
}

//! The transport refusing a notification is the signal that the link is at its limit, so the
//! burst must collapse to the base immediately rather than keep offering over-sized slices.
PBL_TEST(audio_companion, drain_burst_collapses_on_backpressure) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();

  // Deep enough that the ramp reaches its ceiling with a real backlog still behind it: the
  // slices below consume 6+8+10+12+12 batches of 32 frames.
  s_notify_data_succeeds = false;
  for (uint32_t i = 0; i < 6000; i++) {
    prv_feed_frame();
  }
  fake_system_task_callbacks_invoke_pending();
  s_notify_data_succeeds = true;

  pbl_test_assert_eq(prv_run_drain_slice(), 6);
  pbl_test_assert_eq(prv_run_drain_slice(), 8);
  pbl_test_assert_eq(prv_run_drain_slice(), 10);
  pbl_test_assert_eq(prv_run_drain_slice(), 12);
  pbl_test_assert_eq(prv_run_drain_slice(), 12);

  // The link stops accepting: the next slice sends nothing and the burst resets.
  s_notify_data_succeeds = false;
  pbl_test_assert_eq(prv_run_drain_slice(), 0);
  s_notify_data_succeeds = true;
  pbl_test_assert_eq(prv_run_drain_slice(), 6);
}

//! Backpressure is what tells the phone the radio could not keep up, as opposed to the phone
//! having stopped checkpointing. It has to be readable from Info, not just the on-watch menu.
PBL_TEST(audio_companion, info_reports_send_backpressure_events) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();

  uint8_t buf[AUDIO_COMPANION_INFO_SIZE];
  size_t length = sizeof(buf);
  audio_companion_fill_info(buf, &length);
  pbl_test_assert_eq(length, AUDIO_COMPANION_INFO_SIZE);
  AudioCompanionInfo info;
  memcpy(&info, buf, sizeof(info));
  pbl_test_assert_eq(info.info_version, 2);
  pbl_test_assert(info.flags & AUDIO_COMPANION_INFO_FLAG_BACKPRESSURE_COUNTER);
  pbl_test_assert_eq(info.send_backpressure_events, 0);
  // Version 2: the running firmware and the last restart travel with every Info read, so a
  // crash loop is visible from the phone rather than only as an unexplained "disabled".
  pbl_test_assert_eq(info.fw_version_packed, (4u << 24) | (36u << 16) | 0u);
  pbl_test_assert_eq(info.stood_down, 0);
  pbl_test_assert_eq(info.fault_boots, 0);

  s_notify_data_succeeds = false;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  s_notify_data_succeeds = true;

  length = sizeof(buf);
  audio_companion_fill_info(buf, &length);
  memcpy(&info, buf, sizeof(info));
  pbl_test_assert(info.send_backpressure_events > 0);
}

PBL_TEST(audio_companion, reconnect_uses_short_catch_up_burst) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
  pbl_test_assert_eq(s_response_time_period_secs, 0);

  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateIdle);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);

  prv_feed_frames(4);
  s_data_count = 0;

  prv_subscribe(false, true);
  prv_authenticate();
  prv_subscribe(true, true);

  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);
  pbl_test_assert_eq(s_response_time_period_secs, PBL_BT_RESPONSE_TIME_FOREVER);

  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();

  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamStart));
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamData));
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
  pbl_test_assert_eq(s_response_time_period_secs, 0);
}

// Out-of-range reconnect with the real iOS ordering: the receiver subscribes BOTH characteristics
// and only then sends AUTH_REQUEST. The watch must still re-announce STREAM_START (with the RESUME
// flag) for the freshly attached session and resend the frames it buffered while disconnected,
// otherwise the phone has no stream context and silently drops every resumed frame.
PBL_TEST(audio_companion, reconnect_ios_order_reannounces_with_resume_flag) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  // The fresh stream announces with no RESUME flag.
  const CapturedNotification *fresh = prv_find_data_msg(AudioCompanionDataMsgIdStreamStart);
  pbl_test_assert(fresh);
  AudioCompanionStreamStartMsg fresh_msg;
  memcpy(&fresh_msg, fresh->data, sizeof(fresh_msg));
  pbl_test_assert_eq(fresh_msg.flags & AUDIO_COMPANION_STREAM_START_FLAG_RESUME, 0);
  pbl_test_assert_eq(fresh_msg.bit_rate_bps, VOICE_SPEEX_BIT_RATE);

  // Out of range: the watch sees the BLE disconnect and falls back to Idle but keeps the stream
  // active (brief-disconnect bridge), buffering further frames into the spool.
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateIdle);
  prv_feed_frames(4);
  s_data_count = 0;

  // Back in range, iOS order: subscribe both characteristics, THEN authorize.
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  // Draining now re-announces the stream as a RESUME and resends the buffered frames.
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  const CapturedNotification *resumed = prv_find_data_msg(AudioCompanionDataMsgIdStreamStart);
  pbl_test_assert(resumed);
  AudioCompanionStreamStartMsg resumed_msg;
  memcpy(&resumed_msg, resumed->data, sizeof(resumed_msg));
  pbl_test_assert_eq(resumed_msg.flags & AUDIO_COMPANION_STREAM_START_FLAG_RESUME,
                     AUDIO_COMPANION_STREAM_START_FLAG_RESUME);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamData));
}

// A RESUME re-announcement must describe the same stream: same id AND the original stream-birth
// timestamps. Recomputing start_time_ms/start_monotonic_ms at send time made the receiver's
// matching-parameters reattach test fail on every reconnect, so each transport blip minted a new
// segment on the phone.
PBL_TEST(audio_companion, reannounce_resends_stream_birth_timestamps) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  const CapturedNotification *fresh = prv_find_data_msg(AudioCompanionDataMsgIdStreamStart);
  pbl_test_assert(fresh);
  AudioCompanionStreamStartMsg fresh_msg;
  memcpy(&fresh_msg, fresh->data, sizeof(fresh_msg));

  // Time moves on before the reconnect; the re-announcement must not pick it up.
  s_uptime_seconds += 45;
  s_rtc_time += 45;
  s_rtc_ms = 500;

  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(2);
  s_data_count = 0;

  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);

  const CapturedNotification *resumed = prv_find_data_msg(AudioCompanionDataMsgIdStreamStart);
  pbl_test_assert(resumed);
  AudioCompanionStreamStartMsg resumed_msg;
  memcpy(&resumed_msg, resumed->data, sizeof(resumed_msg));
  pbl_test_assert_eq(resumed_msg.flags & AUDIO_COMPANION_STREAM_START_FLAG_RESUME,
                     AUDIO_COMPANION_STREAM_START_FLAG_RESUME);
  pbl_test_assert_eq(resumed_msg.stream_id, fresh_msg.stream_id);
  pbl_test_assert(resumed_msg.start_time_ms == fresh_msg.start_time_ms);
  pbl_test_assert(resumed_msg.start_monotonic_ms == fresh_msg.start_monotonic_ms);

  // A genuinely new stream captures fresh timestamps, not the cached ones.
  audio_companion_set_enabled(false);
  fake_system_task_callbacks_invoke_pending();
  s_data_count = 0;
  audio_companion_set_enabled(true);
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  const CapturedNotification *next = prv_find_data_msg(AudioCompanionDataMsgIdStreamStart);
  pbl_test_assert(next);
  AudioCompanionStreamStartMsg next_msg;
  memcpy(&next_msg, next->data, sizeof(next_msg));
  pbl_test_assert(next_msg.stream_id != fresh_msg.stream_id);
  pbl_test_assert(next_msg.start_time_ms > fresh_msg.start_time_ms);
  pbl_test_assert(next_msg.start_monotonic_ms > fresh_msg.start_monotonic_ms);
}

// The real NimBLE event order on a link drop is: one subscribe(TERM) per CCCD, THEN the
// disconnect event. And on a bonded reconnect the persisted CCCDs are restored (subscribe with
// reason RESTORE) BEFORE the app re-authenticates. Authorization dies with the link, so the
// restore-subscribe alone must not make the session ready — no re-announce and no data until
// AUTH arrives, and then the stream resumes with the same id and the RESUME flag.
PBL_TEST(audio_companion, nimble_order_unsubscribe_then_disconnect_requires_reauth) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  const uint32_t stream_id = prv_current_stream_id();

  // Real order: CCCD teardown first, then the disconnect callback.
  prv_subscribe(false, false);
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(2); // brief-disconnect bridge keeps capturing into the spool
  s_data_count = 0;

  // Bonded reconnect: CCCD restore lands before the app writes AUTH. Nothing may stream yet.
  prv_subscribe(true, true);
  prv_feed_frames(2);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamStart) == NULL);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamData) == NULL);

  // Authorization arrives; only now does the stream re-announce — same id, RESUME flag.
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  const CapturedNotification *resumed = prv_find_data_msg(AudioCompanionDataMsgIdStreamStart);
  pbl_test_assert(resumed);
  AudioCompanionStreamStartMsg resumed_msg;
  memcpy(&resumed_msg, resumed->data, sizeof(resumed_msg));
  pbl_test_assert_eq(resumed_msg.stream_id, stream_id);
  pbl_test_assert_eq(resumed_msg.flags & AUDIO_COMPANION_STREAM_START_FLAG_RESUME,
                     AUDIO_COMPANION_STREAM_START_FLAG_RESUME);
}

// The receiver rebuilt its GATT session on a link the watch never saw drop. On iOS this is the
// common case, not the exotic one: the official Pebble app holds the same ACL, so cancelling and
// re-establishing OUR connection (a resync, an app relaunch, iOS reclaiming the app) produces a
// brand-new receiver session with no stream context -- while the watch sees no BLE disconnect and,
// because iOS may not rewrite an already-enabled CCCD, no subscription change either. The only
// thing the watch hears is a fresh AUTH_REQUEST.
//
// An AUTH_REQUEST is BY DEFINITION a receiver with no stream context, so it must re-announce.
// Without this the watch stayed "attached" to a session that no longer exists, never re-sent
// STREAM_START, and streamed frames the phone dropped on the floor for want of a stream context --
// which is the "watch says Streaming, app says waiting for the watch" deadlock, ended only by the
// user toggling Background Audio.
PBL_TEST(audio_companion, reauth_without_disconnect_reannounces_the_stream) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  const uint32_t stream_id = prv_current_stream_id();

  const CapturedNotification *fresh = prv_find_data_msg(AudioCompanionDataMsgIdStreamStart);
  pbl_test_assert(fresh);
  AudioCompanionStreamStartMsg fresh_msg;
  memcpy(&fresh_msg, fresh->data, sizeof(fresh_msg));
  pbl_test_assert_eq(fresh_msg.flags & AUDIO_COMPANION_STREAM_START_FLAG_RESUME, 0);
  pbl_test_assert_eq(fresh_msg.bit_rate_bps, VOICE_SPEEX_BIT_RATE);

  // No disconnect. No unsubscribe. Just a new session authorizing over the surviving link.
  s_data_count = 0;
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);

  const CapturedNotification *resumed = prv_find_data_msg(AudioCompanionDataMsgIdStreamStart);
  pbl_test_assert(resumed);
  AudioCompanionStreamStartMsg resumed_msg;
  memcpy(&resumed_msg, resumed->data, sizeof(resumed_msg));
  pbl_test_assert_eq(resumed_msg.stream_id, stream_id);
  pbl_test_assert_eq(resumed_msg.flags & AUDIO_COMPANION_STREAM_START_FLAG_RESUME,
                     AUDIO_COMPANION_STREAM_START_FLAG_RESUME);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamData));
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

PBL_TEST(audio_companion, pause_resume_records_explicit_gap) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(1);
  s_data_count = 0;

  uint8_t buf[sizeof(AudioCompanionPauseRequestMsg)];
  size_t length = 0;
  prv_build_pause(buf, &length, 0x30, AudioCompanionPauseReasonPolicy);
  prv_send_control(buf, length);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPolicy);
  pbl_test_assert(!s_mic_running);
  // The frame captured before the pause still goes out; then nothing is left running.
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamData));
  pbl_test_assert(stub_new_timer_get_next() == TIMER_INVALID_ID);
  s_data_count = 0;

  s_uptime_seconds += 2;
  prv_build_resume(buf, &length, 0x31);
  prv_send_control(buf, length);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);
  pbl_test_assert(stub_new_timer_get_next() != TIMER_INVALID_ID);

  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  const CapturedNotification *gap = prv_find_data_msg(AudioCompanionDataMsgIdStreamGap);
  pbl_test_assert(gap);
  AudioCompanionStreamGapMsg gap_msg;
  memcpy(&gap_msg, gap->data, sizeof(gap_msg));
  pbl_test_assert_eq(gap_msg.reason, AudioCompanionGapReasonUserDisabled);
  pbl_test_assert(gap_msg.missing_frame_count >= 1);
}

//! The sample counter is the recording's clock, so a pause must advance it by all the time that
//! passed until audio flows again -- not to the moment the pause was lifted, and not in whole
//! seconds. The microphone takes a moment to deliver its first frame after a restart, and the
//! stationary power-save mute restarts it every two minutes: counting only to the restart lost
//! about two seconds a cycle, a minute an hour, 15 minutes over a night (G17, 2026-10-26).
PBL_TEST(audio_companion, a_pause_advances_the_counter_until_the_first_frame_after_it) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  s_ticks_extra_ms = 300;
  prv_feed_frames(1);

  uint8_t buf[sizeof(AudioCompanionPauseRequestMsg)];
  size_t length = 0;
  prv_build_pause(buf, &length, 0x30, AudioCompanionPauseReasonPolicy);
  prv_send_control(buf, length);
  pbl_test_assert(!s_mic_running);

  // Two minutes and 400 ms off, then the mic takes 900 ms to fill its first frame.
  s_uptime_seconds += 120;
  s_ticks_extra_ms += 400;
  prv_build_resume(buf, &length, 0x31);
  prv_send_control(buf, length);
  pbl_test_assert(s_mic_running);
  s_ticks_extra_ms += 900;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);

  // The first frame after the pause began 20 ms before it arrived: everything from the end of the
  // last frame before it to there is the gap.
  AudioCompanionStreamGapMsg gap;
  pbl_test_assert(prv_last_gap_with_reason(AudioCompanionGapReasonUserDisabled, &gap));
  pbl_test_assert_eq(gap.missing_frame_count, (120000 + 400 + 900 - 20) / 20);
  pbl_test_assert_eq(gap.first_missing_sample_index, AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES);
}

PBL_TEST(audio_companion, forget_receiver_stops_and_revokes) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(1);

  audio_companion_forget_receiver();

  pbl_test_assert(s_auth_forget_called);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateIdle);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamStop));
  const CapturedNotification *revoked = prv_last_control_msg(AudioCompanionCtrlMsgIdRevoked);
  pbl_test_assert(revoked);
}

PBL_TEST(audio_companion, user_pause_ends_stream_and_restart_is_fresh) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamStart));
  const uint32_t first_stream_id = prv_current_stream_id();

  // An explicit user stop ends the stream and pauses capture.
  uint8_t buf[sizeof(AudioCompanionPauseRequestMsg)];
  size_t length = 0;
  prv_build_pause(buf, &length, 0x40, AudioCompanionPauseReasonUser);
  prv_send_control(buf, length);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPolicy);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamStop));

  // Resume starts a brand new stream, not a replay of the pre-stop one.
  s_data_count = 0;
  prv_build_resume(buf, &length, 0x41);
  prv_send_control(buf, length);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);
  const uint32_t second_stream_id = prv_current_stream_id();
  pbl_test_assert(second_stream_id != first_stream_id);
}

PBL_TEST(audio_companion, disconnect_clears_policy_pause) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  // A policy pause keeps the stream but stops capture.
  uint8_t buf[sizeof(AudioCompanionPauseRequestMsg)];
  size_t length = 0;
  prv_build_pause(buf, &length, 0x50, AudioCompanionPauseReasonPolicy);
  prv_send_control(buf, length);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPolicy);

  // The receiver drops the link. The pause must not strand the watch: it falls back to Idle.
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateIdle);

  // Reconnecting resumes streaming instead of staying stuck in PausedPolicy.
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

// The liveness watchdog stops TRANSMITTING, not capturing.
//
// A silent receiver is not an absent one. On iOS the app is routinely suspended, jettisoned, or
// relaunched in the background, and comes back seconds later to reattach to this same stream. The
// watchdog used to stop the microphone after fifteen seconds of phone silence, which deadlocked
// the pair: a suspended bluetooth-central app is only ever woken BY the notifications that had
// just stopped, so nothing restarted either end until the user opened the app by hand. That is
// the whole of "the watch barely records anything unless I'm holding the phone".
//
// So the mic keeps running into the spool, exactly as it does across an ordinary BLE disconnect,
// and the audio captured while the receiver was away is delivered when it returns.
PBL_TEST(audio_companion, liveness_watchdog_keeps_capturing_into_the_spool) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES); // first drain sends STREAM_START + data
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);
  const uint32_t stream_id = prv_current_stream_id();

  // No control traffic for longer than the liveness timeout (15 s). The receiver is presumed gone
  // even though the watch never saw a BLE disconnect (shared link, suspended app, crashed app).
  s_uptime_seconds += 16;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES); // a drain cycle runs the liveness check and trips it
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateAuthorizedIdle);
  // The radio stands down (asserted below by the absence of data), but the microphone does not.
  pbl_test_assert(s_mic_running);

  // Everything captured while the receiver was away is still ours to send.
  s_data_count = 0;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(s_data_count, 0); // nothing is transmitted to a receiver we think is gone

  // A control message proves the receiver is back; streaming resumes and the buffered audio goes
  // out ahead of anything new.
  uint8_t buf[sizeof(AudioCompanionCheckpointMsg)];
  size_t length = 0;
  prv_build_checkpoint(buf, &length, 0x60, stream_id, 0);
  prv_send_control(buf, length);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);
  prv_feed_frames(1);
  pbl_test_assert(s_data_count > 0);
}

// Losing the receiver no longer stops the microphone, so spool saturation is the ONLY thing left
// bounding battery on a watch whose phone has gone quiet. That makes this path load-bearing in a
// way it was not before: previously the liveness watchdog stopped capture after fifteen seconds,
// and the park was a second line of defence behind it. Pin it, because a regression here is a
// microphone that runs until the battery is flat with nothing on the other end.
PBL_TEST(audio_companion, spool_saturation_parks_the_mic_once_the_receiver_is_gone) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);

  // The receiver goes quiet past the liveness window. The mic deliberately keeps running.
  s_uptime_seconds += 16;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateAuthorizedIdle);
  pbl_test_assert(s_mic_running);

  // Starve the heap so the spool cannot grow past its floor, then keep capturing into it. It
  // saturates and starts shedding its OLDEST frames — and the microphone keeps running, because a
  // drop-oldest ring that is full is doing exactly its job: holding the most recent window. This
  // used to park on the very first dropped frame, so an outage a second longer than the ring cost
  // everything after it, and nothing un-parked capture until a receiver reattached.
  audio_companion_spool_test_set_heap_free_bytes(0);
  for (uint32_t i = 0; i < 400; i++) {
    prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  }
  pbl_test_assert(s_mic_running);

  // The audio that fell out of the spool is reported as loss, not silently forgotten.
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.dropped_overflow_frames > 0);
  pbl_test_assert(audio_companion_spool_has_pending_gap());

  // Capture stops only after a LONG absence — long enough to outlast any iOS suspension, memory
  // jettison or walk out of range, and short enough not to run the mic all night for a phone that
  // has been switched off.
  s_uptime_seconds += (10 * 60) + 1;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(!s_mic_running);
}

// Stationary pausing is ON, automatically, with no setting — stopping the microphone releases the
// PDM rails, buffers and clocks that silence suppression cannot, and the Session 17 battery audit
// found that to be the largest win available. What it must not do is trust wrist motion ALONE.
//
// Thirty motionless minutes describes a nightstand, but it equally describes a meeting, a lecture
// or a film, and the watch was switching its microphone off through all of them — then staying off
// until someone shook their wrist. So the gate asks for the other half of the evidence the watch
// already computes: still AND quiet.
PBL_TEST(audio_companion, stationary_needs_quiet_as_well_as_stillness) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(AudioCompanionSilenceModeLight);
  prv_subscribe(true, true);
  prv_authenticate();

  // Someone is talking. Sitting still is not a reason to stop recording them.
  prv_feed_frames(4);
  audio_companion_set_runlevel(RunLevel_Stationary);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);

  // The room goes quiet and the detector engages. NOW stillness means nothing worth recording.
  audio_companion_set_runlevel(RunLevel_Normal);
  prv_feed_silence_frames(1005);
  audio_companion_set_runlevel(RunLevel_Stationary);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);
  pbl_test_assert(!s_mic_running);

  // Coming back reports the pause honestly, as a gap. Cleared first: the quiet that triggered the
  // mute already produced a SilenceSuppressed gap, and this assertion is about the power-save one.
  s_data_count = 0;
  s_uptime_seconds += 3;
  audio_companion_set_runlevel(RunLevel_Normal);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  bool saw_power_save_gap = false;
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].length < sizeof(AudioCompanionStreamGapMsg) ||
        s_data_notifications[i].data[0] != AudioCompanionDataMsgIdStreamGap) {
      continue;
    }
    AudioCompanionStreamGapMsg gap_msg;
    memcpy(&gap_msg, s_data_notifications[i].data, sizeof(gap_msg));
    saw_power_save_gap |= (gap_msg.reason == AudioCompanionGapReasonPowerSave);
  }
  pbl_test_assert(saw_power_save_gap);
}

// The stationary verdict borrows the suppression detector's 98% bar, and measured against the
// real recordings a 6 s window clears that bar only 12% of the time -- a breath or a sleeve is
// enough to fail it -- so a still wrist mostly kept its microphone on all night. Stillness keeps
// accumulating, though, and two motionless hours is a nightstand far more often than a lecture.
// The bar therefore steps down with time spent in Stationary: 98% at first, 95% after half an
// hour there, 90% after ninety minutes. The suppression detector itself is untouched.
PBL_TEST(audio_companion, the_stationary_verdict_relaxes_with_time_still) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(AudioCompanionSilenceModeLight);
  prv_subscribe(true, true);
  prv_authenticate();

  // A room that is quiet 96% of the time: one loud frame in every twenty-five. That never arms
  // suppression (which wants 98%), and it is exactly the room the old verdict could not sleep in.
  for (uint32_t i = 0; i < TEST_LIGHT_WINDOW_FRAMES + 5; i++) {
    prv_feed_frame_at_level((i % 25 == 0) ? 900 : TEST_QUIET_LEVEL);
  }
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);

  // Freshly still: the bar is the mode's own 98%, so the microphone stays on and the question is
  // re-asked on the recheck cadence.
  audio_companion_set_runlevel(RunLevel_Stationary);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);
  const TimerID listen = audio_companion_test_get_power_save_listen_timer();
  pbl_test_assert(listen != TIMER_INVALID_ID);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(listen)), true);

  // Twenty-nine minutes in Stationary: still the strict bar, still on. (The receiver keeps
  // talking across every jump in time here, so the liveness watchdog -- a different policy --
  // does not trip on a phone this test is not simulating.)
  s_uptime_seconds += 29 * 60;
  prv_send_receiver_health(0x31);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  // Past half an hour the bar is 95%, and this 96%-quiet room now counts as empty: mute.
  s_uptime_seconds += 2 * 60;
  prv_send_receiver_health(0x32);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);

  // The next listen window hears a busier room -- one loud frame in twelve, 92% quiet -- which
  // fails the 95% bar, so the microphone stays on...
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true); // window opens
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  for (uint32_t i = 0; i < TEST_LIGHT_WINDOW_FRAMES + 5; i++) {
    prv_feed_frame_at_level((i % 12 == 0) ? 900 : TEST_QUIET_LEVEL);
  }
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true); // window closes: verdict
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);

  // ...until ninety minutes of stillness lowers the bar to 90%, where 92% quiet is a nightstand.
  s_uptime_seconds += 60 * 60;
  prv_send_receiver_health(0x33);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);

  // Leaving Stationary forgets the stillness clock: back in Normal, then Stationary again, the
  // strict bar applies from scratch.
  audio_companion_set_runlevel(RunLevel_Normal);
  pbl_test_assert(s_mic_running);
  for (uint32_t i = 0; i < TEST_LIGHT_WINDOW_FRAMES + 5; i++) {
    prv_feed_frame_at_level((i % 25 == 0) ? 900 : TEST_QUIET_LEVEL);
  }
  fake_system_task_callbacks_invoke_pending();
  audio_companion_set_runlevel(RunLevel_Stationary);
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

// The way back. A stationary mute used to end only on a shake or a button press, so a conversation
// that began while someone sat still was lost outright rather than merely delayed. The watch now
// reopens the microphone on a slow cadence and asks the detector what it heard.
PBL_TEST(audio_companion, a_stationary_mute_reopens_the_mic_to_listen) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(AudioCompanionSilenceModeLight);
  prv_subscribe(true, true);
  prv_authenticate();

  prv_feed_silence_frames(1005);
  audio_companion_set_runlevel(RunLevel_Stationary);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);
  pbl_test_assert(!s_mic_running);

  const TimerID listen = audio_companion_test_get_power_save_listen_timer();
  pbl_test_assert(listen != TIMER_INVALID_ID);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(listen)), true);

  // The window opens: the microphone comes back so the detector can form a view.
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  // Still a quiet room at the end of the window, so mute again and keep saving power.
  prv_feed_silence_frames(1005);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);

  // ...but a window that hears speech keeps the microphone, which is the whole point.
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

//! Thirty seconds of a room, one loud frame in every `loud_every` (0: none), drained as it goes
//! so the capture buffer never fills.
static void prv_feed_stationary_recheck(uint32_t loud_every) {
  for (uint32_t i = 0; i < TEST_30_SECONDS_OF_FRAMES; i++) {
    const bool loud = (loud_every != 0) && (i % loud_every == 0);
    prv_feed_frame_at_level(loud ? 900 : TEST_QUIET_LEVEL);
    if ((i + 1) % TEST_DRAIN_PUSH_FRAMES == 0) {
      s_data_count = 0;
      fake_system_task_callbacks_invoke_pending();
    }
  }
}

static void prv_fire_listen_timer(TimerID listen) {
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
}

//! A still wrist in a quiet room, then people talking: muted, a listen window that hears them,
//! and a recheck of steady conversation (every other frame loud). Returns the listen timer, now
//! timing the next recheck with the microphone on.
static TimerID prv_stationary_conversation(AudioCompanionSilenceMode mode) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(mode);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_silence_frames(1005);
  audio_companion_set_runlevel(RunLevel_Stationary);
  pbl_test_assert(!s_mic_running);
  const TimerID listen = audio_companion_test_get_power_save_listen_timer();
  pbl_test_assert(listen != TIMER_INVALID_ID);

  prv_fire_listen_timer(listen); // the window opens
  pbl_test_assert(s_mic_running);
  prv_feed_frames_at_level(900, TEST_POWER_SAVE_LISTEN_MIN_FRAMES + 50);
  prv_fire_listen_timer(listen); // ...and hears voices
  pbl_test_assert(s_mic_running);
  prv_feed_stationary_recheck(2);
  prv_fire_listen_timer(listen);
  pbl_test_assert(s_mic_running);
  return listen;
}

// A conversation pauses. The plain verdict re-asked every 30 s whether the last few seconds were
// quiet, and the pause between two turns answered yes: the watch cut the conversation, heard it
// still going two minutes later, and cut it again 35 s after that. Once a still wrist has heard
// people talking, Light now waits for two whole quiet minutes before it switches the mic off.
PBL_TEST(audio_companion, a_still_wrist_keeps_listening_through_a_pause_in_talk) {
  const TimerID listen = prv_stationary_conversation(AudioCompanionSilenceModeLight);

  // A minute and a half of quiet: the conversation may still be going. (The third recheck looks
  // back over two minutes that still hold the talk, 12% of it loud.)
  for (int i = 0; i < 3; i++) {
    prv_feed_stationary_recheck(0);
    prv_fire_listen_timer(listen);
    pbl_test_assert(s_mic_running);
  }
  // Two whole quiet minutes: it is over, and the mic goes off.
  prv_feed_stationary_recheck(0);
  prv_fire_listen_timer(listen);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);

  // A conversation that resumes in the next listen window carries straight on with the latch:
  // the first quiet recheck after it does not cut it.
  prv_fire_listen_timer(listen); // the window opens
  prv_feed_frames_at_level(900, TEST_POWER_SAVE_LISTEN_MIN_FRAMES + 50);
  prv_fire_listen_timer(listen);
  pbl_test_assert(s_mic_running);
  prv_feed_stationary_recheck(0);
  prv_fire_listen_timer(listen);
  pbl_test_assert(s_mic_running);
}

// The latch needs talk, not a sound. A rustle that keeps one listen window open costs one 30 s
// recheck, as before, rather than two minutes of microphone.
PBL_TEST(audio_companion, a_rustle_in_a_listen_window_does_not_latch) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(AudioCompanionSilenceModeLight);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_silence_frames(1005);
  audio_companion_set_runlevel(RunLevel_Stationary);
  const TimerID listen = audio_companion_test_get_power_save_listen_timer();

  prv_fire_listen_timer(listen); // the window opens
  for (uint32_t i = 0; i < TEST_POWER_SAVE_LISTEN_MIN_FRAMES + 50; i++) {
    prv_feed_frame_at_level((i % 15 == 0) ? 900 : TEST_QUIET_LEVEL); // 7% loud: not quiet enough
  }
  fake_system_task_callbacks_invoke_pending();
  prv_fire_listen_timer(listen);
  pbl_test_assert(s_mic_running);

  prv_feed_stationary_recheck(0);
  prv_fire_listen_timer(listen);
  pbl_test_assert(!s_mic_running);
}

// Each mode keeps its trade. Balanced waits ninety quiet seconds...
PBL_TEST(audio_companion, balanced_waits_out_a_shorter_pause) {
  const TimerID listen = prv_stationary_conversation(AudioCompanionSilenceModeBalanced);
  for (int i = 0; i < 2; i++) {
    prv_feed_stationary_recheck(0);
    prv_fire_listen_timer(listen);
    pbl_test_assert(s_mic_running);
  }
  prv_feed_stationary_recheck(0);
  prv_fire_listen_timer(listen);
  pbl_test_assert(!s_mic_running);
}

// ...and Aggressive keeps the plain verdict, switching off at the first quiet recheck: it is the
// mode that gives up speech for battery.
PBL_TEST(audio_companion, aggressive_keeps_the_plain_stationary_verdict) {
  const TimerID listen = prv_stationary_conversation(AudioCompanionSilenceModeAggressive);
  prv_feed_stationary_recheck(0);
  prv_fire_listen_timer(listen);
  pbl_test_assert(!s_mic_running);
}

// The three runlevels that are not heuristics and pause unconditionally: the panic/reset path, a
// firmware update, and genuine critical battery.
PBL_TEST(audio_companion, the_non_negotiable_runlevels_always_stop_the_mic) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(1);

  const RunLevel always_pause[] = {
    RunLevel_BareMinimum,
    RunLevel_FirmwareUpdate,
    RunLevel_LowPower,
  };
  for (size_t i = 0; i < (sizeof(always_pause) / sizeof(always_pause[0])); i++) {
    audio_companion_set_runlevel(always_pause[i]);
    pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);
    pbl_test_assert(!s_mic_running);
    audio_companion_set_runlevel(RunLevel_Normal);
    pbl_test_assert(s_mic_running);
  }
}

PBL_TEST(audio_companion, silence_suppression_sends_gap_only_when_audio_resumes) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_suppression_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();

  // Light keeps the whole arming window of quiet before it stops sending, so quiet speech at the
  // head of a stretch is never clipped.
  prv_feed_silence_as_recorded(1005);
  const uint8_t encoded_before_resume = s_encoded_counter;
  pbl_test_assert(encoded_before_resume > 0);
  // The connection interval is deliberately NOT relaxed on the suppression edge any more -- that
  // is gated on the run lasting 30 s, and this run is a few frames old. See
  // test_audio_companion__short_quiet_runs_do_not_renegotiate_the_connection.
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);

  // Once suppression is active, more quiet frames should not create recurring BLE updates.
  s_data_count = 0;
  prv_feed_silence_frames(50);
  pbl_test_assert_eq(s_data_count, 0);
  pbl_test_assert_eq(s_encoded_counter, encoded_before_resume);

  // Meaningful audio resumes: emit one explicit silence gap, then encode/send the loud frame.
  prv_feed_frame_with_sample(800);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_encoded_counter > encoded_before_resume);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);

  const CapturedNotification *gap = prv_find_data_msg(AudioCompanionDataMsgIdStreamGap);
  pbl_test_assert(gap);
  AudioCompanionStreamGapMsg gap_msg;
  memcpy(&gap_msg, gap->data, sizeof(gap_msg));
  pbl_test_assert_eq(gap_msg.reason, AudioCompanionGapReasonSilenceSuppressed);
  pbl_test_assert(gap_msg.missing_frame_count >= 50);
}

PBL_TEST(audio_companion, light_silence_suppression_resumes_on_quiet_speech) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(AudioCompanionSilenceModeLight);
  prv_subscribe(true, true);
  prv_authenticate();

  prv_feed_silence_as_recorded(1005);
  const uint8_t encoded_before_resume = s_encoded_counter;
  pbl_test_assert(encoded_before_resume > 0);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);

  s_data_count = 0;
  prv_feed_silence_frames(50);
  pbl_test_assert_eq(s_encoded_counter, encoded_before_resume);

  // Quiet, audible speech: above the resume threshold but nowhere near the old exit threshold of
  // 64, which used to keep the watch silent through it until a louder spike arrived. Fed as an AC
  // frame because the detector high-passes -- a constant offset at this level is wrist noise, not
  // a voice, and is correctly ignored.
  prv_feed_frame_at_level(48);
  fake_system_task_callbacks_invoke_pending();

  pbl_test_assert_eq(s_encoded_counter, encoded_before_resume + 1);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);

  const CapturedNotification *gap = prv_find_data_msg(AudioCompanionDataMsgIdStreamGap);
  pbl_test_assert(gap);
  AudioCompanionStreamGapMsg gap_msg;
  memcpy(&gap_msg, gap->data, sizeof(gap_msg));
  pbl_test_assert_eq(gap_msg.reason, AudioCompanionGapReasonSilenceSuppressed);
  pbl_test_assert(gap_msg.missing_frame_count >= 50);
}

// While silence suppression is active the watch sends nothing, so the drain timer stops -- and
// the drain timer is the only caller of the receiver-liveness check. The check itself also skips
// while suppressing, on purpose: on iOS a healthy receiver is suspended during the quiet PRECISELY
// because no notifications are arriving to wake it, and stopping capture on a working receiver
// would be far worse than the bug being prevented.
//
// The result was that the watchdog was not merely skipped, it was off. A receiver that really was
// gone -- app force-quit, phone rebooted -- left the microphone running and the state reading
// Streaming for as long as the room stayed quiet. So: probe, and stop only if nobody answers.
PBL_TEST(audio_companion, silence_probe_asks_before_presuming_the_receiver_gone) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(AudioCompanionSilenceModeLight);
  prv_subscribe(true, true);
  prv_authenticate();

  // Long enough to enter suppression. On a real watch the repeating drain timer is what stands
  // itself down once the spool has emptied; here it has to be fired explicitly.
  prv_feed_silence_frames(1005);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  const TimerID probe = prv_drain_until_silence_probe_armed();
  pbl_test_assert(probe != TIMER_INVALID_ID);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(probe)), true);

  // First firing PROBES: a control notification (which is what wakes a suspended iOS app).
  s_control_count = 0;
  pbl_test_assert_eq((bool)(stub_new_timer_fire(probe)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(prv_last_control_msg(AudioCompanionCtrlMsgIdStateChanged));
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(probe)), true);

  // A receiver that answers is asleep, not gone: capture keeps running and the long cadence
  // resumes.
  prv_send_receiver_health(0x40);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(probe)), true);

  // Nobody answers the next one, so the watch stops talking to it — but keeps the microphone, and
  // spools, because an unanswered probe is most often a suspended app that is about to come back.
  // Only spool saturation parks the mic, which is the same policy an ordinary disconnect gets.
  pbl_test_assert_eq((bool)(stub_new_timer_fire(probe)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(probe)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateAuthorizedIdle);
  pbl_test_assert_eq((bool)(s_mic_running), true);
}

// ...and audio resuming retires the probe outright: the drain timer is running again, and it
// calls the liveness check itself.
PBL_TEST(audio_companion, silence_probe_stands_down_when_audio_resumes) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(AudioCompanionSilenceModeLight);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_silence_frames(1005);
  const TimerID probe = prv_drain_until_silence_probe_armed();
  pbl_test_assert(probe != TIMER_INVALID_ID);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(probe)), true);

  prv_feed_frames(4);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(probe)), false);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

// First pairing, and the only path with a human in the middle of it. A receiver that
// re-authorizes while the watch is still waiting for the person to answer is the SAME receiver on
// a NEW GATT session -- an app relaunch, or a resync on an ACL the watch never saw drop, either of
// which happens easily inside the sixty seconds someone takes to look at their wrist.
//
// The consent answer is addressed by request token. Answering the FIRST requester's token names a
// token the app has already forgotten, so it drops the reply and never authorizes -- and nothing
// clears that, because the consent state is cleared only by a BLE disconnect that by construction
// did not happen. Both sides then wait forever.
PBL_TEST(audio_companion, consent_answers_the_latest_requester) {
  s_auth_eval = AudioCompanionAuthEvalNoReceiver;
  audio_companion_set_consent_handler(prv_consent_handler);
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);

  uint8_t buf[64];
  size_t length = 0;
  prv_build_auth_request(buf, &length, 0x11);
  prv_send_control(buf, length);
  pbl_test_assert_eq((bool)(s_consent_prompted), true);

  // The app's session is rebuilt mid-prompt and it asks again with a fresh token.
  prv_build_auth_request(buf, &length, 0x22);
  prv_send_control(buf, length);

  s_control_count = 0;
  audio_companion_handle_consent_response(true);
  fake_system_task_callbacks_invoke_pending();

  const CapturedNotification *result = prv_last_control_msg(AudioCompanionCtrlMsgIdAuthResult);
  pbl_test_assert(result);
  AudioCompanionAuthResultMsg msg;
  memcpy(&msg, result->data, sizeof(msg));
  pbl_test_assert_eq(msg.status, AudioCompanionAuthStatusOk);
  pbl_test_assert_eq(msg.request_token, 0x22);
}

// ...and a DIFFERENT receiver asking mid-prompt must not be able to steal the answer the person
// is about to give to the first one.
PBL_TEST(audio_companion, consent_ignores_a_different_receiver_mid_prompt) {
  s_auth_eval = AudioCompanionAuthEvalNoReceiver;
  audio_companion_set_consent_handler(prv_consent_handler);
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);

  uint8_t buf[64];
  size_t length = 0;
  prv_build_auth_request(buf, &length, 0x11);
  prv_send_control(buf, length);

  // Same message shape, different receiver id.
  prv_build_auth_request(buf, &length, 0x33);
  buf[offsetof(AudioCompanionAuthRequestHeader, receiver_id)] ^= 0xFF;
  prv_send_control(buf, length);

  s_control_count = 0;
  audio_companion_handle_consent_response(true);
  fake_system_task_callbacks_invoke_pending();

  const CapturedNotification *result = prv_last_control_msg(AudioCompanionCtrlMsgIdAuthResult);
  pbl_test_assert(result);
  AudioCompanionAuthResultMsg msg;
  memcpy(&msg, result->data, sizeof(msg));
  pbl_test_assert_eq(msg.request_token, 0x11);
}

PBL_TEST(audio_companion, prefs_loaded_restores_settings_after_boot) {
  // setUp ran audio_companion_init() with silence suppression off, mirroring the boot order where
  // the service initializes before the shell prefs file is loaded.
  pbl_test_assert_eq((bool)(audio_companion_get_silence_suppression_enabled()), false);

  // The prefs file loads later carrying the user's persisted choices; the reload hook must apply
  // them so a reboot does not revert to compile-time defaults.
  s_pref_silence_mode = AudioCompanionSilenceModeBalanced;
  s_pref_pause_stationary = false;
  audio_companion_handle_prefs_loaded();

  pbl_test_assert_eq((bool)(audio_companion_get_silence_suppression_enabled()), true);
  pbl_test_assert_eq(audio_companion_get_silence_mode(), AudioCompanionSilenceModeBalanced);
}

PBL_TEST(audio_companion, silence_suppression_can_be_disabled) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_suppression_enabled(false);
  prv_subscribe(true, true);
  prv_authenticate();

  prv_feed_silence_frames(170);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(s_encoded_counter, 170);
}

// The mic driver invokes the data handler under its own mutex, and the handler takes the service
// lock -- so the driver lock is always acquired before the service lock on the capture path.
// Capture transitions must therefore reach the driver with the service lock released, or KernelBG
// (mid-dispatch, holding the driver mutex, waiting on the service lock) deadlocks against whatever
// task is starting/stopping capture, and the task watchdog reboots the watch. prv_assert_service_
// lock_not_held() in the mic fakes enforces the invariant; these cases drive the transitions that
// arrive from a task other than the one running the mic dispatch.
PBL_TEST(audio_companion, capture_transitions_never_enter_mic_under_service_lock) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert(s_mic_running);

  // Dictation on the App task: voice calls the conflict hook while KernelBG is dispatching frames.
  prv_feed_frame();
  audio_companion_mic_conflict_begin();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedConflict);
  audio_companion_mic_conflict_end();
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  // Runlevel changes arrive from KernelMain (stationary service, low power). LowPower rather than
  // Stationary because this test is about LOCK ORDER, and stationary now pauses only when the room
  // is also quiet — which would make the assertion below depend on the silence detector.
  prv_feed_frame();
  audio_companion_set_runlevel(RunLevel_LowPower);
  pbl_test_assert(!s_mic_running);
  audio_companion_set_runlevel(RunLevel_Normal);
  pbl_test_assert(s_mic_running);

  // The settings UI runs on the App task.
  prv_feed_frame();
  audio_companion_set_enabled(false);
  pbl_test_assert(!s_mic_running);
  audio_companion_set_enabled(true);
  pbl_test_assert(s_mic_running);
}

// A mic_start() that loses the race for the driver must settle on PausedConflict instead of
// leaving the applier retrying a start it can never complete.
PBL_TEST(audio_companion, mic_unavailable_settles_on_conflict_and_recovers) {
  audio_companion_set_enabled(true);
  s_mic_start_succeeds = false;
  prv_subscribe(true, true);
  prv_authenticate();

  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedConflict);

  // The latch must not wedge the service: once the mic frees up, a pause/resume cycle retries.
  s_mic_start_succeeds = true;
  audio_companion_mic_conflict_begin();
  audio_companion_mic_conflict_end();
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

// ...and it must recover with NOBODY doing anything, which is the case that actually happens.
//
// The comment on this branch used to claim "the next event to reach prv_reevaluate_locked()
// retries". In steady state there is no such event: re-evaluation needs a subscription change, a
// disconnect, an AUTH/consent/enable, a mic-conflict hook, a runlevel change, a battery event that
// CROSSES a threshold, or a checkpoint whose pause flag CHANGED. The phone's ordinary traffic hits
// none of them -- RECEIVER_HEALTH just ACKs and an unchanged checkpoint returns early. So
// dictation holding the mic for a few seconds, or voice_speex_init() losing a malloc race, became
// a permanent PausedConflict.
PBL_TEST(audio_companion, a_mic_conflict_retries_itself) {
  audio_companion_set_enabled(true);
  s_mic_start_succeeds = false;
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedConflict);

  const TimerID retry = audio_companion_test_get_capture_retry_timer();
  pbl_test_assert(retry != TIMER_INVALID_ID);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(retry)), true);

  // Still unavailable: it backs off and stays armed rather than giving up.
  pbl_test_assert_eq((bool)(stub_new_timer_fire(retry)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(retry)), true);

  // The mic frees up. No user gesture, no reconnect, no runlevel change -- just the retry.
  s_mic_start_succeeds = true;
  pbl_test_assert_eq((bool)(stub_new_timer_fire(retry)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(retry)), false);
}

// ---- mic_manager arbitration ----
//
// Recording is the manager's background client. A foreground app or dictation wanting the mic
// gets it, the pause is a mic-conflict gap rather than silence, and recording comes back by
// itself once the mic is free.

static int16_t s_other_mic_buffer[AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES];

static void prv_other_mic_handler(int16_t *samples, size_t sample_count, void *context) {
}

static bool prv_other_takes_mic(MicClient client) {
  return mic_manager_acquire(client, prv_other_mic_handler, NULL, s_other_mic_buffer,
                             AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES, NULL, NULL);
}

PBL_TEST(audio_companion, an_app_takes_the_mic_and_recording_resumes_after) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
  // Recording alone never makes an app see the mic as busy
  pbl_test_assert(!mic_manager_is_busy());

  pbl_test_assert(prv_other_takes_mic(MicClientAppCapture));
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientAppCapture);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedConflict);
  pbl_test_assert_eq(prv_diag().mic_conflicts, 1);

  s_uptime_seconds += 5;
  mic_manager_release(MicClientAppCapture);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  s_data_count = 0;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  AudioCompanionStreamGapMsg gap;
  pbl_test_assert(prv_last_gap_with_reason(AudioCompanionGapReasonMicConflict, &gap));
  // The whole time the app had the mic, up to the first frame after it
  pbl_test_assert_eq(gap.missing_frame_count, (5000 - 20) / 20);
}

PBL_TEST(audio_companion, dictation_stops_recording_at_its_start_and_gives_the_mic_back) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);

  mic_manager_set_dictation_active(true);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedConflict);
  pbl_test_assert_eq(prv_diag().mic_conflicts, 1);

  pbl_test_assert(prv_other_takes_mic(MicClientVoiceDictation));
  mic_manager_release(MicClientVoiceDictation);
  fake_system_task_callbacks_invoke_pending();
  // Still the dictation session's until it ends
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedConflict);

  mic_manager_set_dictation_active(false);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

PBL_TEST(audio_companion, recording_waits_for_an_app_already_on_the_mic) {
  pbl_test_assert(prv_other_takes_mic(MicClientAppStream));
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientAppStream);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedConflict);

  mic_manager_release(MicClientAppStream);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

// The boot-time flight recorder is the only thing that survives a watchdog reset, so it has to
// carry the OS's stuck-task evidence -- not just the fault class.
PBL_TEST(audio_companion, boot_trace_captures_watchdog_stuck_task) {
  s_last_reboot_reason = RebootReasonCode_Watchdog;
  s_last_reboot_reason_full = (RebootReason){
    .code = RebootReasonCode_Watchdog,
    // Task watchdog channel masks: fed NewTimers, PULSE, KernelMain (0, 2, 3) of all four active;
    // channel 1 is KernelBackground in the map of the boot that reset.
    .data8 = {0x0d, 0x0f},
    .watchdog = {
      .stuck_task_pc = 0x0801a2c4,
      .stuck_task_lr = 0x0801a1f0,
      .stuck_task_callback = 0x0800e3a8,
    },
  };
  s_pref_enabled = true;

  audio_companion_handle_prefs_loaded();

  AudioCompanionRebootTrace trace;
  audio_companion_get_reboot_trace(&trace);
  const AudioCompanionRebootTraceEntry *last = audio_companion_reboot_trace_newest(&trace);
  pbl_test_assert(last != NULL);
  pbl_test_assert_eq(last->reason_code, RebootReasonCode_Watchdog);
  pbl_test_assert_eq(last->fault_pc, 0x0801a2c4);
  pbl_test_assert_eq(last->fault_lr, 0x0801a1f0);
  pbl_test_assert_eq(last->fault_extra, 0x0800e3a8);
  pbl_test_assert(last->flags & AudioCompanionRebootTraceFlagEnabled);
  pbl_test_assert_str_eq(audio_companion_reboot_trace_stuck_task_name(last), "KernelBG");
  pbl_test_assert_eq(last->watchdog_mask, (1 << PebbleTask_SysWorkqHigh) |
                                              (1 << PebbleTask_SysWorkq) | (1 << PebbleTask_Main));
  // Persisted too, so the detail is still there after the next boot.
  pbl_test_assert_eq(s_saved_reboot_trace.total_error_reboots, 1);
}

// Channels follow registration order, not task identity: read through a map that does not
// describe the boot that reset, the masks would name the wrong task. Without one, name none.
PBL_TEST(audio_companion, boot_trace_names_no_task_without_a_channel_map) {
  s_wdt_channel_map_present = false;
  s_last_reboot_reason = RebootReasonCode_Watchdog;
  s_last_reboot_reason_full = (RebootReason){
    .code = RebootReasonCode_Watchdog,
    .data8 = {0x0d, 0x0f},
    .watchdog = {.stuck_task_pc = 0x0801a2c4},
  };

  audio_companion_handle_prefs_loaded();

  AudioCompanionRebootTrace trace;
  audio_companion_get_reboot_trace(&trace);
  const AudioCompanionRebootTraceEntry *last = audio_companion_reboot_trace_newest(&trace);
  pbl_test_assert_eq(last->reason_code, RebootReasonCode_Watchdog);
  pbl_test_assert_eq(last->fault_pc, 0x0801a2c4);
  pbl_test_assert_eq(last->watchdog_mask, 0);
  pbl_test_assert(audio_companion_reboot_trace_stuck_task_name(last) == NULL);
}

// The next boot reads this boot's masks through this boot's map, saved once every channel is up.
PBL_TEST(audio_companion, boot_saves_its_watchdog_channel_map) {
  s_wdt_threads[0] = PebbleTask_SysWorkqHigh;
  s_wdt_threads[1] = PebbleTask_BTHost;
  s_wdt_threads[2] = PebbleTask_SysWorkq;
  s_wdt_threads[3] = PebbleTask_Main;

  audio_companion_handle_prefs_loaded();
  pbl_test_assert_eq(s_wdt_channel_map_saves, 0);

  // Saved a minute after boot, through the system task (flash I/O).
  TimerID save_timer = TIMER_INVALID_ID;
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_fake_work_pending) && save_timer == TIMER_INVALID_ID;
       i++) {
    TimerID id = s_fake_work_pending[i];
    if (stub_new_timer_is_scheduled(id) && stub_new_timer_timeout(id) == 60 * 1000) {
      save_timer = id;
    }
  }
  pbl_test_assert(save_timer != TIMER_INVALID_ID);
  pbl_test_assert(stub_new_timer_fire(save_timer));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_wdt_channel_map_saves, 1);
  pbl_test_assert_eq(s_wdt_channel_map[0], PebbleTask_SysWorkqHigh);
  pbl_test_assert_eq(s_wdt_channel_map[1], PebbleTask_BTHost);
  pbl_test_assert_eq(s_wdt_channel_map[2], PebbleTask_SysWorkq);
  pbl_test_assert_eq(s_wdt_channel_map[3], PebbleTask_Main);
  pbl_test_assert_eq(s_wdt_channel_map[4], AUDIO_COMPANION_WDT_CHANNEL_NONE);
}

// A hang the task watchdog cannot see ends in a hardware watchdog reset with no reason recorded.
// That is a crash, not a benign restart, and the fault-loop stand-down has to count it.
PBL_TEST(audio_companion, hardware_watchdog_reset_counts_as_a_fault) {
  s_pref_enabled = true;
  s_last_reboot_reason = RebootReasonCode_Watchdog;

  audio_companion_handle_prefs_loaded();

  AudioCompanionRebootTrace trace;
  audio_companion_get_reboot_trace(&trace);
  const AudioCompanionRebootTraceEntry *last = audio_companion_reboot_trace_newest(&trace);
  pbl_test_assert_eq(last->reason_code, AUDIO_COMPANION_REBOOT_REASON_HW_WATCHDOG);
  pbl_test_assert_eq(trace.total_error_reboots, 1);
  pbl_test_assert_eq(trace.consecutive_fault_boots, 1);
}

PBL_TEST(audio_companion, unknown_restart_without_watchdog_flag_is_not_a_fault) {
  s_pref_enabled = true;
  s_last_reboot_reason = RebootReasonCode_Unknown;

  audio_companion_handle_prefs_loaded();

  AudioCompanionRebootTrace trace;
  audio_companion_get_reboot_trace(&trace);
  pbl_test_assert_eq(audio_companion_reboot_trace_newest(&trace)->reason_code,
                     RebootReasonCode_Unknown);
  pbl_test_assert_eq(trace.total_error_reboots, 0);
}

PBL_TEST(audio_companion, boot_trace_captures_event_queue_full_detail) {
  s_last_reboot_reason = RebootReasonCode_EventQueueFull;
  s_last_reboot_reason_full = (RebootReason){
    .code = RebootReasonCode_EventQueueFull,
    .event_queue = {
      .push_lr = 0x08001111,
      .current_event = 0x08002222,
      .dropped_event = 0x08003333,
    },
  };

  audio_companion_handle_prefs_loaded();

  AudioCompanionRebootTrace trace;
  audio_companion_get_reboot_trace(&trace);
  const AudioCompanionRebootTraceEntry *last = audio_companion_reboot_trace_newest(&trace);
  pbl_test_assert(last != NULL);
  pbl_test_assert_eq(last->fault_pc, 0x08001111);
  pbl_test_assert_eq(last->fault_lr, 0x08002222);
  pbl_test_assert_eq(last->fault_extra, 0x08003333);
  // No watchdog bitsets recorded for a non-watchdog reset: do not name a bogus stuck task.
  pbl_test_assert(audio_companion_reboot_trace_stuck_task_name(last) == NULL);
}

// A background feature must never be able to push the watch into recovery firmware. Three fault
// boots without a healthy session in between means the crash is reproducing on every boot, so the
// feature stands down rather than riding the watch down to a reflash.
PBL_TEST(audio_companion, stands_down_after_repeated_fault_boots) {
  s_pref_enabled = true;
  s_last_reboot_reason = RebootReasonCode_Watchdog;
  s_last_reboot_reason_full = (RebootReason){.code = RebootReasonCode_Watchdog};

  // Each boot lands soon after the last, so the crash run is never broken by a healthy session.
  for (int i = 1; i <= AUDIO_COMPANION_FAULT_LOOP_THRESHOLD; i++) {
    s_rtc_time = 1000 + (i * 60);
    audio_companion_test_force_reboot_trace_capture();
    audio_companion_handle_prefs_loaded();
  }

  pbl_test_assert_eq((bool)(s_pref_enabled), false);
  pbl_test_assert_eq((bool)(audio_companion_is_enabled()), false);
  pbl_test_assert(!s_mic_running);
  // The run is cleared so re-enabling is not immediately undone on the next boot.
  pbl_test_assert_eq(s_saved_reboot_trace.consecutive_fault_boots, 0);
}

PBL_TEST(audio_companion, healthy_session_breaks_the_fault_run) {
  s_pref_enabled = true;
  s_last_reboot_reason = RebootReasonCode_Watchdog;
  s_last_reboot_reason_full = (RebootReason){.code = RebootReasonCode_Watchdog};

  // Two quick crashes, then one that only came after a long healthy session: a one-off after a
  // day of uptime is not a loop and must not disable the feature.
  const uint32_t times[] = {1000, 1060, 1120 + (24 * 60 * 60)};
  for (size_t i = 0; i < 3; i++) {
    s_rtc_time = (time_t)times[i];
    audio_companion_test_force_reboot_trace_capture();
    audio_companion_handle_prefs_loaded();
  }

  pbl_test_assert_eq((bool)(s_pref_enabled), true);
  pbl_test_assert_eq(s_saved_reboot_trace.consecutive_fault_boots, 1);
}

PBL_TEST(audio_companion, benign_reboots_never_stand_down) {
  s_pref_enabled = true;
  s_last_reboot_reason = RebootReasonCode_SoftwareUpdate;
  s_last_reboot_reason_full = (RebootReason){.code = RebootReasonCode_SoftwareUpdate};

  for (int i = 1; i <= AUDIO_COMPANION_FAULT_LOOP_THRESHOLD + 2; i++) {
    s_rtc_time = 1000 + (i * 60);
    audio_companion_test_force_reboot_trace_capture();
    audio_companion_handle_prefs_loaded();
  }

  pbl_test_assert_eq((bool)(s_pref_enabled), true);
  pbl_test_assert_eq(s_saved_reboot_trace.consecutive_fault_boots, 0);
}

// ================================================================================================
// Silence detector
//
// Context for everything below: this feature shipped default-on, was wired end to end, and
// produced exactly ZERO suppressed-silence gaps across 88 days and 116 hours of real recording.
// The cause was arithmetic, not plumbing -- the entry rule asked for 250 CONSECUTIVE 20 ms frames
// under the threshold and reset its counter on the first frame at or above it, and a room that a
// person calls silent still produces a transient every few seconds. These tests pin the rule that
// replaced it, and each is written so that a wrong constant fails rather than passes.
// ================================================================================================

//! Arming takes one whole window and not one frame less. Fails if window_frames moves, if the
//! old off-by-one comes back, or if the window is counted from the wrong place.
PBL_TEST(audio_companion, light_arms_after_exactly_one_window_of_quiet) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);

  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES - 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);
  pbl_test_assert_eq(s_encoded_frames, TEST_LIGHT_WINDOW_FRAMES - 1);

  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);
  // The frame that completes the window is itself skipped: the evidence was already in.
  pbl_test_assert_eq(s_encoded_frames, TEST_LIGHT_WINDOW_FRAMES - 1);
  pbl_test_assert_eq(prv_diag().suppressed_silence_frames, 1);
  pbl_test_assert_eq(prv_diag().silence_runs, 1);
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
PBL_TEST(audio_companion, power_windows_distinguish_skipped_frames_and_reset_only_work) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  struct audio_companion_work w;
  audio_companion_take_work(&w);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES + 10);
  audio_companion_take_work(&w);
  pbl_test_assert_eq(w.input, TEST_LIGHT_WINDOW_FRAMES + 10);
  pbl_test_assert_eq(w.quiet, 11);
  pbl_test_assert_eq(w.first_calls, TEST_LIGHT_WINDOW_FRAMES - 1);
  pbl_test_assert_eq(w.second_calls, 0);
  pbl_test_assert_eq(w.primary, (uint64_t)w.first_calls * 20000000U);
  pbl_test_assert_eq(w.max_encode_cycles, 20000000U);
  pbl_test_assert_eq(w.secondary, 0);
  pbl_test_assert_eq(w.stored, w.first_calls);
  pbl_test_assert(w.batches > 0 && w.bytes > 0);
  pbl_test_assert_eq(w.frames, prv_diag().sent_frames);
  audio_companion_take_work(&w);
  pbl_test_assert_eq(w.input, 0);
  pbl_test_assert_eq(w.primary, 0);
  pbl_test_assert_eq(w.bytes, 0);
  pbl_test_assert_eq(prv_diag().suppressed_silence_frames, 11);
}
#endif

//! The 88-day bug, as a regression test. One loud frame in the middle of a quiet stretch used to
//! send the counter back to zero; now it costs one bit out of the window.
PBL_TEST(audio_companion, a_single_loud_frame_no_longer_restarts_the_quiet_window) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);

  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 100);
  prv_feed_frames_at_level(900, 1); // a door, a chair, a knock against the desk
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES - 102);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);

  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);
}

//! ...but the tolerance is 2% and not more. Both halves matter: the first assertion fails if the
//! quiet fraction is loosened, the second if it is tightened.
PBL_TEST(audio_companion, the_quiet_window_tolerates_two_percent_and_no_more) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);

  prv_feed_frames_at_level(900, TEST_LIGHT_MAX_LOUD_IN_WINDOW + 1);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL,
                           TEST_LIGHT_WINDOW_FRAMES - (TEST_LIGHT_MAX_LOUD_IN_WINDOW + 1));
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false); // 979/1000 is not 98%

  // One more quiet frame ages the oldest loud one out of the window: 980/1000 is exactly 98%.
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);
}

//! Resume is a SEPARATE and LOWER threshold than quiet, and one frame is always enough.
//!
//! The shipped code resumed at `exit_threshold` (64) -- above the quiet threshold -- after up to
//! five confirming frames. Simulated over 116.5 h of this watch's own recordings that clipped the
//! onset of 52% of utterances following a quiet stretch and destroyed 206 of them outright. With
//! resume below quiet and no confirmation, the same corpus gives zero destroyed and a p99 clip of
//! 0 ms. This test pins both halves: a frame under the resume threshold stays suppressed, and the
//! frame that reaches it is ENCODED rather than spent confirming.
PBL_TEST(audio_companion, light_resumes_below_the_quiet_threshold_and_keeps_that_frame) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 50);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);

  const uint32_t encoded_before = s_encoded_frames;
  s_data_count = 0;

  prv_feed_frames_at_level(TEST_LIGHT_RESUME_THRESHOLD - 1, 1);
  pbl_test_assert_eq(s_encoded_frames, encoded_before);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);

  // Still below the QUIET threshold, so this frame is not "speech" by the entry rule -- and it
  // resumes anyway. That asymmetry is the whole design.
  pbl_test_assert(TEST_LIGHT_RESUME_THRESHOLD < TEST_LIGHT_QUIET_THRESHOLD);
  prv_feed_frames_at_level(TEST_LIGHT_RESUME_THRESHOLD, 1);
  pbl_test_assert_eq(s_encoded_frames, encoded_before + 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);

  // 1 arming frame + 50 + the frame below the resume threshold, and the gap claims exactly those.
  AudioCompanionStreamGapMsg gap;
  pbl_test_assert(prv_last_gap_with_reason(AudioCompanionGapReasonSilenceSuppressed, &gap));
  pbl_test_assert_eq(gap.missing_frame_count, 52);
  pbl_test_assert_eq(prv_diag().suppressed_silence_frames, 52);
}

//! Why a mean over 20 ms and not a peak. Every frame here contains a 0.125 ms knock at amplitude
//! 800 -- a hundred times the quiet threshold -- and the frame average dilutes it to 7, so the
//! room reads as quiet. Swap this rule for anything peak-based and suppression stops firing on a
//! real wrist, which is precisely the failure being fixed.
PBL_TEST(audio_companion, a_short_transient_inside_a_quiet_frame_is_not_speech) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);

  for (uint32_t i = 0; i < TEST_LIGHT_WINDOW_FRAMES; i++) {
    prv_feed_frame_with_transient(2, 800, 2);
  }
  fake_system_task_callbacks_invoke_pending();

  pbl_test_assert(prv_diag().silence_level < TEST_LIGHT_QUIET_THRESHOLD);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);
}

//! What the detector must NOT measure. A steady offset is the shape wrist movement, sleeve
//! contact and body-conducted thump make: loud by any raw measure, entirely below the frequencies
//! a person speaks at, and discarded by Speex -- so no recording can ever show it and no threshold
//! derived from one would be meaningful. Simulation could not reconcile "never fires at threshold
//! 40" with the decoded audio by a factor of nine, and this is the leading explanation.
PBL_TEST(audio_companion, the_detector_ignores_sub_audio_rumble) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);

  for (uint32_t i = 0; i < TEST_LIGHT_WINDOW_FRAMES; i++) {
    prv_feed_frame_with_sample(200);
  }
  fake_system_task_callbacks_invoke_pending();

  const AudioCompanionDiagnostics diag = prv_diag();
  pbl_test_assert_eq(diag.silence_raw_level, 200);
  pbl_test_assert(diag.silence_level < TEST_LIGHT_QUIET_THRESHOLD);
  pbl_test_assert_eq((bool)(diag.silence_suppressing), true);
}

//! The high-pass has to DECAY, from either sign, and integer state is where that goes wrong.
//!
//! With the filter memory held as a plain int and a pole at 0.99, `(A * y) >> 15` is an arithmetic
//! shift: it floors, so y = -99 maps back to -99 and stays there. A single negative-going step --
//! an arm coming to rest on a desk -- would then pin the reported level at ~99, five times the
//! quiet threshold, for the rest of the session, and the detector would never fire again. That is
//! the same shape of failure this whole change exists to fix, one layer down.
PBL_TEST(audio_companion, the_high_pass_decays_after_a_negative_step) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);

  for (uint32_t i = 0; i < 4; i++) {
    prv_feed_frame_with_sample(500); // rumble on
  }
  for (uint32_t i = 0; i < 8; i++) {
    prv_feed_frame_with_sample(0); // ...and off again
  }
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_diag().silence_level, 0);

  // ...and the detector still arms afterwards, which is exactly what a latched filter prevented.
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);
}

//! The window is deliberately NOT emptied on resume -- a cough costs the frames it occupies plus
//! the re-arm hangover, not a fresh 20 s window. The hangover is what stops the rule collapsing
//! into a per-frame transmit gate that suppresses the pauses between words ~2,700 times an hour.
PBL_TEST(audio_companion, re_arming_costs_the_hangover_and_not_a_whole_window) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);

  prv_feed_frames_at_level(900, 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);

  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_REARM_FRAMES - 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);
  pbl_test_assert_eq(prv_diag().silence_runs, 2);
}

//! Balanced is a different threshold AND a different window, and changing mode ends whatever run
//! was in progress. It used to end one only when switching to Off, which left a live run and a
//! half-filled window being judged by rules they were not collected under.
PBL_TEST(audio_companion, changing_mode_ends_the_run_and_re_arms_from_scratch) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);

  s_data_count = 0;
  const uint32_t suppressed_by_light = prv_diag().suppressed_silence_frames;
  audio_companion_set_silence_mode(AudioCompanionSilenceModeBalanced);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);
  pbl_test_assert_eq(prv_diag().silence_enter_threshold, TEST_BALANCED_QUIET_THRESHOLD);
  pbl_test_assert_eq(prv_diag().silence_resume_threshold, TEST_BALANCED_RESUME_THRESHOLD);

  // 9 is speech to Light and quiet to Balanced, so this stretch also proves the new threshold is
  // in force rather than the old one, and that the window restarted rather than carrying over.
  pbl_test_assert(TEST_LIGHT_QUIET_THRESHOLD <= 9 && 9 < TEST_BALANCED_QUIET_THRESHOLD);
  prv_feed_frames_at_level(9, TEST_BALANCED_WINDOW_FRAMES - 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);
  prv_feed_frames_at_level(9, 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);

  // The Light run was closed honestly rather than merged into the Balanced one: the gap the mode
  // change produced covers exactly what Light skipped. (It reaches the phone on the next drain
  // tick, which the frames above provide.)
  AudioCompanionStreamGapMsg gap;
  pbl_test_assert(prv_last_gap_with_reason(AudioCompanionGapReasonSilenceSuppressed, &gap));
  pbl_test_assert_eq(gap.missing_frame_count, suppressed_by_light);
}

//! Aggressive is the short-window level, and its resume threshold sits closest to its quiet
//! threshold -- which is what buys the extra airtime and what costs the occasional 20 ms trim.
PBL_TEST(audio_companion, aggressive_uses_a_short_window_and_a_higher_resume) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeAggressive);
  prv_feed_frames_at_level(10, TEST_AGGRESSIVE_WINDOW_FRAMES - 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);
  prv_feed_frames_at_level(10, 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);

  // A level that would have resumed Light stays suppressed here.
  pbl_test_assert(TEST_LIGHT_RESUME_THRESHOLD < TEST_AGGRESSIVE_RESUME_THRESHOLD);
  prv_feed_frames_at_level(TEST_AGGRESSIVE_RESUME_THRESHOLD - 1, 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);

  const uint32_t encoded_before = s_encoded_frames;
  prv_feed_frames_at_level(TEST_AGGRESSIVE_RESUME_THRESHOLD, 1);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);
  pbl_test_assert_eq(s_encoded_frames, encoded_before + 1);
}

//! Continuous audio, silence, and resumed speech share the slow BLE profile.
PBL_TEST(audio_companion, quiet_does_not_change_the_connection_profile) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  for (int i = 0; i < TEST_LIGHT_WINDOW_FRAMES / TEST_DRAIN_PUSH_FRAMES; i++) {
    prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_DRAIN_PUSH_FRAMES);
    pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
  }
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);

  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_30_SECONDS_OF_FRAMES);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);

  prv_feed_frames_at_level(900, 1);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
}

//! The stationary power-save mute reads the detector at the end of each listen window, so the
//! verdict has to be reachable inside that window. It was `s_silence_suppressing` against a
//! 5,000 ms window while the default mode needed 5,000 ms of quiet to become true, so it could
//! never be reached and the mute -- the ONLY thing that stops mic_start() -- could not re-engage
//! after its first listen.
//!
//! The fix is on the verdict rather than the window: arming windows are 5-20 s and stretching
//! every listen to fit the longest would leave the microphone on for a sixth of each cycle, which
//! is most of what the mute saves. The mute asks the narrower question over what it did hear.
//! Frames delivered in real time: each one ends 20 ms after the last on the tick clock.
static void prv_feed_timed_frames_at_level(uint32_t amplitude, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    s_ticks_extra_ms += AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS;
    prv_feed_frame_at_level(amplitude);
  }
}

//! A night on the nightstand: the stationary mute switches the mic off for two minutes and back
//! on for a listen window, over and over, and the mic takes most of a second to deliver its first
//! frame each time. Through all of it the sample counter has to stay on the clock -- the phone
//! files every recording by it. It lost about two seconds a cycle before (G17, 2026-10-26).
PBL_TEST(audio_companion, stationary_listen_cycles_keep_the_counter_on_time) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  const uint64_t born = pbl_uptime_ticks();
  prv_feed_timed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES);
  audio_companion_set_runlevel(RunLevel_Stationary);
  pbl_test_assert(!s_mic_running);

  const TimerID listen = audio_companion_test_get_power_save_listen_timer();
  const uint32_t cycles = 10;
  for (uint32_t cycle = 0; cycle < cycles; cycle++) {
    s_data_count = 0;
    s_uptime_seconds += 120;
    s_ticks_extra_ms += 37 * cycle;           // the windows open at no particular point of a second
    prv_send_receiver_health((uint8_t)cycle); // the phone keeps the link alive meanwhile
    pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true); // the window opens
    fake_system_task_callbacks_invoke_pending();
    pbl_test_assert(s_mic_running);
    s_ticks_extra_ms += 900; // the mic starting up
    const uint32_t window_frames =
        stub_new_timer_timeout(listen) / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS;
    prv_feed_timed_frames_at_level(TEST_QUIET_LEVEL, window_frames);
    pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true); // the window closes, still quiet
    fake_system_task_callbacks_invoke_pending();
    pbl_test_assert(!s_mic_running);
  }

  // The wrist moves, and the first frame after the last pause is the clock to check: it lands
  // right after the power-save gap, and it began just after this.
  prv_send_receiver_health(0x40);
  audio_companion_set_runlevel(RunLevel_Normal);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  s_ticks_extra_ms += 900;
  const uint64_t began_ms = (pbl_uptime_ticks() - born) * 1000 / PBL_TICK_HZ;
  s_data_count = 0;
  prv_feed_timed_frames_at_level(900, TEST_DRAIN_PUSH_FRAMES);
  fake_system_task_callbacks_invoke_pending();

  AudioCompanionStreamGapMsg gap;
  pbl_test_assert(prv_last_gap_with_reason(AudioCompanionGapReasonPowerSave, &gap));
  const uint64_t counted =
      gap.first_missing_sample_index +
      (uint64_t)gap.missing_frame_count * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES;
  const int64_t behind_ms = (int64_t)began_ms - (int64_t)(counted / 16);
  // Within a frame either way, after twenty minutes and ten restarts.
  pbl_test_assert(behind_ms <= AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS);
  pbl_test_assert(behind_ms >= -AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS);
}

PBL_TEST(audio_companion, the_power_save_listen_window_can_reach_a_verdict) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);

  audio_companion_set_runlevel(RunLevel_Stationary);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);
  pbl_test_assert(!s_mic_running);

  const TimerID listen = audio_companion_test_get_power_save_listen_timer();
  pbl_test_assert(listen != TIMER_INVALID_ID);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true); // the window opens
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);

  const uint32_t window_frames =
      stub_new_timer_timeout(listen) / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS;
  pbl_test_assert(window_frames > TEST_POWER_SAVE_LISTEN_MIN_FRAMES);

  // A quiet room for the whole window: the mute must re-engage when it closes.
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, window_frames);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true); // the window closes
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);

  // ...and a window that hears speech keeps the microphone, which is the point of asking.
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  prv_feed_frames_at_level(900, window_frames);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(listen)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
}

//! Receiver traffic used to assign TIMER_INVALID_ID over the power-save and capture-retry handles
//! instead of stopping the timers. That forgets a timer rather than stopping it: the old one
//! stays scheduled and its slot in task_timer.c's fixed pool is never returned, while the next
//! arm allocates a fresh one. The phone talks to the watch every 0.5-2 s, so this ran constantly,
//! and exhausting that pool is a PBL_ASSERTN -- a watch reset with no obvious cause.
PBL_TEST(audio_companion, receiver_traffic_does_not_leak_the_power_save_timer) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES);

  audio_companion_set_runlevel(RunLevel_Stationary);
  const TimerID listen = audio_companion_test_get_power_save_listen_timer();
  pbl_test_assert(listen != TIMER_INVALID_ID);

  for (int i = 0; i < 5; i++) {
    prv_send_receiver_health((uint8_t)(0x50 + i));
    fake_system_task_callbacks_invoke_pending();
    // The handle survives the keepalive, and so does the timer behind it.
    pbl_test_assert(audio_companion_test_get_power_save_listen_timer() == listen);
    pbl_test_assert_eq((bool)(stub_new_timer_is_scheduled(listen)), true);
    audio_companion_set_runlevel(RunLevel_Normal);
    audio_companion_set_runlevel(RunLevel_Stationary);
  }
}

//! The counter existed for three months and was never displayed, so "it has never fired" was
//! indistinguishable from "nobody looked". Diagnostics now carry the whole picture: how much was
//! skipped, how many runs, the live level with and without the high-pass, both thresholds it is
//! judged against, and how full the window is.
PBL_TEST(audio_companion, diagnostics_report_what_the_detector_is_doing) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);

  prv_feed_frames_at_level(120, 10);
  AudioCompanionDiagnostics diag = prv_diag();
  pbl_test_assert_eq(diag.silence_level, 120);
  pbl_test_assert_eq(diag.silence_enter_threshold, TEST_LIGHT_QUIET_THRESHOLD);
  pbl_test_assert_eq(diag.silence_resume_threshold, TEST_LIGHT_RESUME_THRESHOLD);
  pbl_test_assert_eq(diag.silence_quiet_permille, 0);
  pbl_test_assert_eq(diag.suppressed_silence_frames, 0);
  pbl_test_assert_eq((bool)(diag.silence_suppressing), false);

  // Ten loud frames then ninety quiet ones: 90% of what has been seen so far.
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 90);
  diag = prv_diag();
  pbl_test_assert_eq(diag.silence_level, TEST_QUIET_LEVEL);
  pbl_test_assert_eq(diag.silence_quiet_permille, 900);

  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES);
  diag = prv_diag();
  pbl_test_assert_eq((bool)(diag.silence_suppressing), true);
  pbl_test_assert(diag.suppressed_silence_frames > 0);
  pbl_test_assert_eq(diag.silence_runs, 1);

  // Off means off: no thresholds to report and no detector running.
  audio_companion_set_silence_mode(AudioCompanionSilenceModeOff);
  fake_system_task_callbacks_invoke_pending();
  diag = prv_diag();
  pbl_test_assert_eq(diag.silence_enter_threshold, 0);
  pbl_test_assert_eq(diag.silence_resume_threshold, 0);
  pbl_test_assert_eq((bool)(diag.silence_suppressing), false);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES + 10);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), false);
}

//! Suppression saves the encoder and the radio; it does NOT release the microphone's PDM rails,
//! buffers and clocks, which the Session 17 battery audit found to be the dominant cost. The
//! offline park used to be driven only from the encoded path, so a quiet room plus a receiver
//! that was never coming back would have held the microphone open until the battery was flat --
//! a hazard that could not happen while the detector was unable to fire, and can now.
PBL_TEST(audio_companion, quiet_does_not_keep_the_mic_alive_for_a_receiver_that_is_gone) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES + 5);
  pbl_test_assert_eq((bool)(prv_diag().silence_suppressing), true);
  pbl_test_assert(s_mic_running);

  // The probe goes out during the quiet and nobody answers, so the receiver really is gone.
  const TimerID probe = prv_drain_until_silence_probe_armed();
  pbl_test_assert(probe != TIMER_INVALID_ID);
  pbl_test_assert_eq((bool)(stub_new_timer_fire(probe)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq((bool)(stub_new_timer_fire(probe)), true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateAuthorizedIdle);
  // Still capturing on purpose: an unanswered probe is usually an iOS app that iOS suspended.
  pbl_test_assert(s_mic_running);

  // The room stays quiet, so nothing is ever encoded and the spool never saturates. Time is the
  // only thing left that can stop the microphone.
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 10);
  pbl_test_assert(s_mic_running);
  s_uptime_seconds += (10 * 60) + 1;
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 10);
  pbl_test_assert(!s_mic_running);
}

// A receiver that (re)authorizes while capture is paused must still be told about the stream
// before it is handed a single frame or gap record. The re-announcement used to be requested
// only from the streaming branch of the state machine, so a session that attached during a
// power-save pause left with `need_stream_start` clear -- and the next drain, whenever it came,
// sent the spool's frames and pending gaps for a stream the receiver had never heard of. On
// 2026-09-09 that was a fresh phone process re-authorizing on the same BLE connection into a
// stationary mute: 686 frames with nowhere to go, six gap notices dropped, and a full link
// rebuild to recover.
PBL_TEST(audio_companion, reauth_during_a_pause_reannounces_before_any_data) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(!audio_companion_test_stream_reannounce_pending());

  // Capture pauses for power save; the stream itself stays active.
  audio_companion_set_runlevel(RunLevel_LowPower);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);
  pbl_test_assert(!s_mic_running);

  // The receiver process dies and a new one attaches on the same connection: it re-subscribes
  // and re-authorizes while the watch is still paused.
  prv_subscribe(false, false);
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);

  // The fresh session's first data message is now the stream's re-announcement.
  pbl_test_assert(audio_companion_test_stream_reannounce_pending());

  // ...and when capture resumes, that is exactly what it hears first, flagged as a RESUME.
  s_data_count = 0;
  audio_companion_set_runlevel(RunLevel_Normal);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(s_data_count > 0);
  pbl_test_assert_eq(s_data_notifications[0].data[0], AudioCompanionDataMsgIdStreamStart);
  AudioCompanionStreamStartMsg start;
  memcpy(&start, s_data_notifications[0].data, sizeof(start));
  pbl_test_assert_eq(start.flags & AUDIO_COMPANION_STREAM_START_FLAG_RESUME,
                     AUDIO_COMPANION_STREAM_START_FLAG_RESUME);
  pbl_test_assert(!audio_companion_test_stream_reannounce_pending());
}
// Stationary turns the radio off in the upstream runlevel table, which ends the stream the
// companion exists for (every :00 link drop in the 2026-10-12 field log). While capture is
// enabled and a receiver is bound, Bluetooth stays up in Stationary -- and only there: the
// low-power runlevels and a disabled or unbound companion keep upstream's behaviour.
PBL_TEST(audio_companion, keeps_bluetooth_up_in_stationary_only_while_in_use) {
  audio_companion_set_enabled(true);
  fake_system_task_callbacks_invoke_pending();
  s_auth_receiver_exists = true;

  pbl_test_assert(audio_companion_keeps_bluetooth_enabled(RunLevel_Stationary));
  pbl_test_assert(!audio_companion_keeps_bluetooth_enabled(RunLevel_LowPower));
  pbl_test_assert(!audio_companion_keeps_bluetooth_enabled(RunLevel_BareMinimum));
  pbl_test_assert(!audio_companion_keeps_bluetooth_enabled(RunLevel_FirmwareUpdate));
  pbl_test_assert(!audio_companion_keeps_bluetooth_enabled(RunLevel_Normal));

  s_auth_receiver_exists = false;
  pbl_test_assert(!audio_companion_keeps_bluetooth_enabled(RunLevel_Stationary));

  s_auth_receiver_exists = true;
  audio_companion_set_enabled(false);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!audio_companion_keeps_bluetooth_enabled(RunLevel_Stationary));
}

// The table helper: a mask hit enables; an override keeps a service on in a runlevel its mask
// excludes, and nothing else.
static bool s_keep_stationary;
static bool prv_keep_in_stationary(RunLevel runlevel) {
  return s_keep_stationary && runlevel == RunLevel_Stationary;
}
static void prv_noop_enable(bool enable) {
  (void)enable;
}

PBL_TEST(audio_companion, runlevel_setting_override) {
  const struct ServiceRunLevelSetting fixed = {
    .set_enable_fn = prv_noop_enable,
    .enable_mask = R_Normal,
  };
  pbl_test_assert(runlevel_setting_enabled(&fixed, RunLevel_Normal));
  pbl_test_assert(!runlevel_setting_enabled(&fixed, RunLevel_Stationary));

  const struct ServiceRunLevelSetting overridable = {
    .set_enable_fn = prv_noop_enable,
    .enable_mask = R_Normal,
    .keep_enabled_fn = prv_keep_in_stationary,
  };
  s_keep_stationary = false;
  pbl_test_assert(!runlevel_setting_enabled(&overridable, RunLevel_Stationary));
  s_keep_stationary = true;
  pbl_test_assert(runlevel_setting_enabled(&overridable, RunLevel_Stationary));
  pbl_test_assert(!runlevel_setting_enabled(&overridable, RunLevel_LowPower));
  pbl_test_assert(runlevel_setting_enabled(&overridable, RunLevel_Normal));
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
// ---- Push-to-talk (PROTOCOL.md 4.4) ----
//
// The facts the product's privacy promise rests on are pinned here: the mic runs for a question
// only while the button is held, a short press sends nothing at all, and a question never lands
// in the recording -- with recording paused, not one frame of it reaches the spool.

//! Mirrored from audio_companion.c.
#define TEST_PTT_PRE_ROLL_MAX_FRAMES (75)
#define TEST_PTT_TAIL_FRAMES         (6)
#define TEST_PTT_TOO_SHORT_FRAMES    (40)
#define TEST_PTT_MAX_FRAMES          (AUDIO_COMPANION_PTT_MAX_SECONDS * 1000 / 20)

static uint16_t s_ptt_next_frame;

static void prv_ptt_receiver_ready(bool recording) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  if (!recording) {
    uint8_t buf[sizeof(AudioCompanionPauseRequestMsg)];
    size_t length = 0;
    prv_build_pause(buf, &length, 0x40, AudioCompanionPauseReasonUser);
    prv_send_control(buf, length);
    pbl_test_assert(!s_mic_running);
  }
  s_control_count = 0;
  s_data_count = 0;
  s_ptt_next_frame = 0;
}

typedef struct {
  int starts;
  int ends;
  int cancels;
  int picks;
  AudioCompanionPttEventMsg start;
  AudioCompanionPttEventMsg last;
} PttEvents;

static PttEvents prv_ptt_events(void) {
  PttEvents events = {0};
  for (uint32_t i = 0; i < s_control_count; i++) {
    const CapturedNotification *n = &s_control_notifications[i];
    if (n->length != sizeof(AudioCompanionPttEventMsg) ||
        n->data[0] != AudioCompanionCtrlMsgIdPttEvent) {
      continue;
    }
    AudioCompanionPttEventMsg msg;
    memcpy(&msg, n->data, sizeof(msg));
    switch (msg.event) {
      case AudioCompanionPttEventStart:
        events.starts++;
        events.start = msg;
        break;
      case AudioCompanionPttEventEnd:
        events.ends++;
        break;
      case AudioCompanionPttEventCancel:
        events.cancels++;
        break;
      case AudioCompanionPttEventPick:
        events.picks++;
        break;
    }
    events.last = msg;
  }
  return events;
}

//! Takes the PTT_AUDIO messages sent so far, checking the frame numbers run on with no hole and
//! every entry is a whole Speex frame. Returns the frames taken.
static uint32_t prv_take_ptt_audio(uint8_t turn) {
  uint32_t frames = 0;
  for (uint32_t i = 0; i < s_data_count; i++) {
    const CapturedNotification *n = &s_data_notifications[i];
    if (n->length == 0 || n->data[0] != AudioCompanionDataMsgIdPttAudio) {
      continue;
    }
    AudioCompanionPttAudioHeader header;
    pbl_test_assert(n->length >= sizeof(header));
    memcpy(&header, n->data, sizeof(header));
    pbl_test_assert_eq(header.turn, turn);
    pbl_test_assert_eq(header.first_frame, s_ptt_next_frame);
    size_t offset = sizeof(header);
    for (uint8_t f = 0; f < header.frame_count; f++) {
      pbl_test_assert(offset + 2 <= n->length);
      const uint16_t length = (uint16_t)(n->data[offset] | (n->data[offset + 1] << 8));
      pbl_test_assert_eq(length, s_encoded_length);
      pbl_test_assert_eq(n->data[offset + 2], 0x53); // the fake encoder's frame marker
      offset += 2 + length;
    }
    pbl_test_assert_eq(offset, n->length);
    s_ptt_next_frame += header.frame_count;
    frames += header.frame_count;
  }
  return frames;
}

static bool prv_any_data_msg(uint8_t msg_id) {
  return prv_find_data_msg(msg_id) != NULL;
}

//! Feeds frames in slices small enough for the capture buffer, taking the question's audio as it
//! goes. Returns the PTT frames sent.
static uint32_t prv_feed_question_frames(uint32_t count, uint8_t turn) {
  uint32_t sent = 0;
  while (count > 0) {
    const uint32_t slice = PBL_MIN(count, 16);
    prv_feed_frames(slice);
    sent += prv_take_ptt_audio(turn);
    s_data_count = 0;
    count -= slice;
  }
  return sent;
}

static AudioCompanionAssistantView prv_view(void) {
  AudioCompanionAssistantView view;
  audio_companion_assistant_get_view(&view);
  return view;
}

static void prv_send_assistant_update(uint8_t token, uint8_t turn, uint8_t kind, uint8_t detail,
                                      const char *text) {
  uint8_t
      buf[sizeof(AudioCompanionAssistantUpdateHeader) + AUDIO_COMPANION_ASSISTANT_TEXT_MAX_BYTES];
  const size_t length = text ? strlen(text) : 0;
  pbl_test_assert(length <= AUDIO_COMPANION_ASSISTANT_TEXT_MAX_BYTES);
  const AudioCompanionAssistantUpdateHeader header = {
    .msg_id = AudioCompanionCtrlMsgIdAssistantUpdate,
    .request_token = token,
    .turn = turn,
    .kind = kind,
    .detail = detail,
    .length = (uint8_t)length,
  };
  memcpy(buf, &header, sizeof(header));
  if (length) {
    memcpy(buf + sizeof(header), text, length);
  }
  prv_send_control(buf, sizeof(header) + length);
}

static uint8_t prv_last_ack_status(uint8_t token) {
  const CapturedNotification *ack = prv_last_control_msg(AudioCompanionCtrlMsgIdAck);
  pbl_test_assert(ack);
  AudioCompanionAckMsg msg;
  memcpy(&msg, ack->data, sizeof(msg));
  pbl_test_assert_eq(msg.request_token, token);
  return msg.status;
}

//! Asks a whole question: press, hold past the commit, speak `frames`, release, tail. Returns
//! the question's turn.
static uint8_t prv_ask_question(uint32_t frames) {
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(20); // the 400 ms hold
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  const uint8_t turn = prv_view().turn;
  prv_feed_question_frames(frames, turn);
  audio_companion_ptt_handle_button(BUTTON_ID_SELECT, false);
  prv_feed_question_frames(TEST_PTT_TAIL_FRAMES, turn);
  return turn;
}

PBL_TEST(audio_companion, ptt_a_short_press_sends_nothing_and_stops_the_mic) {
  prv_ptt_receiver_ready(false);
  pbl_test_assert(audio_companion_ptt_available());

  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerQuickLaunch));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running); // listening from the press, so the first words are kept
  prv_feed_frames(10);

  // Released before the hold counts: a press that opened the launcher, not a question.
  audio_companion_ptt_handle_button(BUTTON_ID_SELECT, false);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(prv_ptt_events().starts, 0);
  pbl_test_assert_eq(prv_ptt_events().cancels, 0);
  pbl_test_assert(!prv_any_data_msg(AudioCompanionDataMsgIdPttAudio));
  pbl_test_assert(!prv_any_data_msg(AudioCompanionDataMsgIdStreamData));
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseIdle);
}

PBL_TEST(audio_companion, ptt_a_question_goes_out_whole_and_never_into_the_recording) {
  prv_ptt_receiver_ready(false);

  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(20);
  // Held but not yet confirmed: the pre-roll stays on the watch.
  pbl_test_assert_eq(prv_ptt_events().starts, 0);
  pbl_test_assert(!prv_any_data_msg(AudioCompanionDataMsgIdPttAudio));

  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  const PttEvents started = prv_ptt_events();
  pbl_test_assert_eq(started.starts, 1);
  pbl_test_assert_eq(started.start.detail, AudioCompanionPttTriggerInApp);
  pbl_test_assert_eq(started.start.max_seconds, AUDIO_COMPANION_PTT_MAX_SECONDS);
  const uint8_t turn = started.start.turn;
  pbl_test_assert(turn != 0);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseListening);
  pbl_test_assert_eq(prv_view().turn, turn);
  // The link is quick for the question.
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);

  // The pre-roll leads, from frame 0.
  uint32_t sent = prv_take_ptt_audio(turn);
  s_data_count = 0;
  sent += prv_feed_question_frames(100, turn);
  pbl_test_assert(s_mic_running);

  audio_companion_ptt_handle_button(BUTTON_ID_SELECT, false);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseSending);
  pbl_test_assert(s_mic_running); // the tail: the last syllable is still in the mic's buffer
  sent += prv_feed_question_frames(TEST_PTT_TAIL_FRAMES, turn);

  const PttEvents ended = prv_ptt_events();
  pbl_test_assert_eq(ended.ends, 1);
  pbl_test_assert_eq(ended.last.detail, AudioCompanionPttEndReleased);
  pbl_test_assert_eq(ended.last.frame_count, 20 + 100 + TEST_PTT_TAIL_FRAMES);
  pbl_test_assert_eq(sent, ended.last.frame_count);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseWaiting);

  // The mic is off again, and recording, paused throughout, got none of it.
  pbl_test_assert(!s_mic_running);
  pbl_test_assert(!prv_any_data_msg(AudioCompanionDataMsgIdStreamData));
  pbl_test_assert_eq(audio_companion_spool_frames_pending_send(), 0);
}

// The longest pre-roll fits the queue at the size of a real Speex frame: a question held back until
// the last moment still goes out from its first word.
PBL_TEST(audio_companion, ptt_the_longest_pre_roll_fits_at_the_real_frame_size) {
  s_encoded_length = (VOICE_SPEEX_BIT_RATE / 50 + 7) / 8;
  prv_ptt_receiver_ready(false);
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  fake_system_task_callbacks_invoke_pending();
  for (uint32_t fed = 0; fed < TEST_PTT_PRE_ROLL_MAX_FRAMES; fed += 15) {
    prv_feed_frames(15);
  }

  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  const uint8_t turn = prv_view().turn;
  uint32_t sent = prv_take_ptt_audio(turn); // fails unless it starts at frame 0
  s_data_count = 0;
  sent += prv_feed_question_frames(48, turn);
  pbl_test_assert_eq(sent, TEST_PTT_PRE_ROLL_MAX_FRAMES + 48);
  audio_companion_ptt_handle_button(BUTTON_ID_SELECT, false);
  prv_feed_question_frames(TEST_PTT_TAIL_FRAMES, turn);
}

PBL_TEST(audio_companion, ptt_with_recording_on_both_hear_and_the_mic_stays_on) {
  prv_ptt_receiver_ready(true);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(prv_any_data_msg(AudioCompanionDataMsgIdStreamData));
  s_data_count = 0;

  const uint8_t turn = prv_ask_question(50);
  pbl_test_assert_eq(prv_ptt_events().ends, 1);
  pbl_test_assert_eq(prv_ptt_events().last.frame_count, 20 + 50 + TEST_PTT_TAIL_FRAMES);
  pbl_test_assert(turn != 0);
  // The recording kept the room while the question was asked, and keeps the mic after it.
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(prv_any_data_msg(AudioCompanionDataMsgIdStreamData));
}

PBL_TEST(audio_companion, ptt_releasing_right_after_the_commit_cancels) {
  prv_ptt_receiver_ready(false);
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerQuickLaunch));
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(20);
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(TEST_PTT_TOO_SHORT_FRAMES - 5);

  audio_companion_ptt_handle_button(BUTTON_ID_SELECT, false);
  fake_system_task_callbacks_invoke_pending();
  const PttEvents events = prv_ptt_events();
  pbl_test_assert_eq(events.cancels, 1);
  pbl_test_assert_eq(events.ends, 0);
  pbl_test_assert_eq(events.last.detail, AudioCompanionPttCancelTooShort);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseIdle);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
}

PBL_TEST(audio_companion, ptt_a_hold_that_is_never_confirmed_lets_the_mic_go) {
  prv_ptt_receiver_ready(false);
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_UP, AudioCompanionPttTriggerQuickLaunch));
  fake_system_task_callbacks_invoke_pending();
  // A combo or a scroll took the hold: nothing commits and nothing releases it.
  prv_feed_frames(TEST_PTT_PRE_ROLL_MAX_FRAMES + 1);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(prv_ptt_events().starts, 0);
  pbl_test_assert(!prv_any_data_msg(AudioCompanionDataMsgIdPttAudio));
  // And a later release of that button is nothing.
  audio_companion_ptt_handle_button(BUTTON_ID_UP, false);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_control_count, 0);
}

PBL_TEST(audio_companion, ptt_the_question_ends_itself_at_the_limit) {
  prv_ptt_receiver_ready(false);
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  fake_system_task_callbacks_invoke_pending();
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  const uint8_t turn = prv_view().turn;
  const uint32_t sent = prv_feed_question_frames(TEST_PTT_MAX_FRAMES + 40, turn);

  const PttEvents events = prv_ptt_events();
  pbl_test_assert_eq(events.ends, 1);
  pbl_test_assert_eq(events.last.detail, AudioCompanionPttEndMaxLength);
  pbl_test_assert_eq(events.last.frame_count, TEST_PTT_MAX_FRAMES);
  pbl_test_assert_eq(sent, TEST_PTT_MAX_FRAMES);
  pbl_test_assert(prv_view().reached_max);
  pbl_test_assert(!s_mic_running);
  // Letting go afterwards changes nothing.
  audio_companion_ptt_handle_button(BUTTON_ID_SELECT, false);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_ptt_events().ends, 1);
}

PBL_TEST(audio_companion, ptt_needs_a_receiver) {
  audio_companion_set_enabled(true);
  pbl_test_assert(!audio_companion_ptt_available());
  pbl_test_assert(!audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerQuickLaunch));
  pbl_test_assert(!s_mic_running);
  // The Quick Launch hold still opens the screen, which says why.
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionAssistantView view = prv_view();
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseError);
  pbl_test_assert_eq(view.error, AUDIO_COMPANION_ASSISTANT_ERROR_PHONE_UNAVAILABLE);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(s_control_count, 0);
}

PBL_TEST(audio_companion, ptt_losing_the_phone_mid_question_says_so) {
  prv_ptt_receiver_ready(false);
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  fake_system_task_callbacks_invoke_pending();
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(10);

  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionAssistantView view = prv_view();
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseError);
  pbl_test_assert_eq(view.error, AUDIO_COMPANION_ASSISTANT_ERROR_PHONE_UNAVAILABLE);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
}

PBL_TEST(audio_companion, ptt_the_critical_runlevels_still_win) {
  prv_ptt_receiver_ready(false);
  audio_companion_set_runlevel(RunLevel_LowPower);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  pbl_test_assert(!s_mic_running);

  audio_companion_set_runlevel(RunLevel_Normal);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  fake_system_task_callbacks_invoke_pending();
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_mic_running);
  audio_companion_set_runlevel(RunLevel_FirmwareUpdate);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseError);
  pbl_test_assert_eq(prv_view().error, AUDIO_COMPANION_ASSISTANT_ERROR_MIC_UNAVAILABLE);
}

PBL_TEST(audio_companion, ptt_a_low_battery_pause_does_not_stop_a_question) {
  prv_ptt_receiver_ready(true);
  s_battery_state = (BatteryChargeState){.charge_percent = 5};
  pbl_test_assert(s_battery_subscriber);
  s_battery_subscriber->fn(nullptr, s_battery_subscriber->context);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running); // the recording paused for the battery

  const uint8_t turn = prv_ask_question(40);
  pbl_test_assert(turn != 0);
  pbl_test_assert_eq(prv_ptt_events().ends, 1);
  pbl_test_assert(!s_mic_running);
}

PBL_TEST(audio_companion, ptt_the_answer_reaches_the_screen) {
  prv_ptt_receiver_ready(false);
  const uint8_t turn = prv_ask_question(40);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseWaiting);

  prv_send_assistant_update(0x70, turn, AudioCompanionAssistantUpdateHeard, 0,
                            "what's on my calendar");
  pbl_test_assert_eq(prv_last_ack_status(0x70), AudioCompanionAckStatusOk);
  prv_send_assistant_update(0x71, turn, AudioCompanionAssistantUpdateAnswer, 0, "Lunch with Sam ");
  prv_send_assistant_update(0x72, turn, AudioCompanionAssistantUpdateAnswer, 0, "at noon.");
  // Words for an older question are not shown.
  prv_send_assistant_update(0x73, (uint8_t)(turn + 1), AudioCompanionAssistantUpdateAnswer, 0,
                            " Stale.");
  pbl_test_assert_eq(prv_last_ack_status(0x73), AudioCompanionAckStatusOk);
  AudioCompanionAssistantView view = prv_view();
  pbl_test_assert_str_eq(view.heard, "what's on my calendar");
  pbl_test_assert_str_eq(view.answer, "Lunch with Sam at noon.");
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseAnswering);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);

  prv_send_assistant_update(0x74, turn, AudioCompanionAssistantUpdateDone, 0, NULL);
  view = prv_view();
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseDone);
  // Answered: the link goes back to its idle pace.
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);

  // Closing the screen keeps the answer for the next visit; a word after Done adds nothing.
  audio_companion_assistant_screen_closed();
  prv_send_assistant_update(0x75, turn, AudioCompanionAssistantUpdateAnswer, 0, " Late.");
  view = prv_view();
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseDone);
  pbl_test_assert_str_eq(view.answer, "Lunch with Sam at noon.");
}

PBL_TEST(audio_companion, ptt_no_word_from_the_phone_ends_as_no_answer) {
  prv_ptt_receiver_ready(false);
  prv_ask_question(40);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseWaiting);
  const TimerID quiet = audio_companion_test_get_ptt_quiet_timer();
  pbl_test_assert(quiet != TIMER_INVALID_ID && stub_new_timer_is_scheduled(quiet));

  // A minute and a half of quiet: the link slows down, and the question waits on (Muse can work
  // for minutes, and the phone ends a question itself).
  pbl_test_assert(stub_new_timer_fire(quiet));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseWaiting);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
  pbl_test_assert(stub_new_timer_is_scheduled(quiet));

  // A quarter of an hour with no word: the phone went silent, and the watch gives up.
  pbl_test_assert(stub_new_timer_fire(quiet));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseError);
  pbl_test_assert_eq(prv_view().error, AudioCompanionAssistantErrorNoAnswer);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
}

// ---- The conversation outlives its screen (PROTOCOL.md 4.4, capability bit5) ----

static int s_notify_builds;
static int s_notify_posts;
static int s_notify_removes;
static AudioCompanionAssistantView s_notified_view;
static Uuid s_removed_ids[8];

static void *prv_fake_notification_build(const AudioCompanionAssistantView *view) {
  s_notify_builds++;
  s_notified_view = *view;
  return &s_notified_view;
}

static void prv_fake_notification_post(void *built, Uuid *id_out) {
  pbl_test_assert(built == &s_notified_view);
  s_notify_posts++;
  *id_out = (Uuid){.byte0 = (uint8_t)s_notify_posts};
}

static void prv_fake_notification_remove(const Uuid *id) {
  if (s_notify_removes < (int)(sizeof(s_removed_ids) / sizeof(s_removed_ids[0]))) {
    s_removed_ids[s_notify_removes] = *id;
  }
  s_notify_removes++;
}

static const AudioCompanionAssistantNotifier s_fake_notifier = {
  .build = prv_fake_notification_build,
  .post = prv_fake_notification_post,
  .remove = prv_fake_notification_remove,
};

static void prv_install_fake_notifier(void) {
  s_notify_builds = 0;
  s_notify_posts = 0;
  s_notify_removes = 0;
  memset(&s_notified_view, 0, sizeof(s_notified_view));
  audio_companion_assistant_set_notifier(&s_fake_notifier);
}

//! Answers `turn` with `answer` and the options, then Done.
static void prv_answer(uint8_t turn, const char *answer, const char *const *options, int count) {
  prv_send_assistant_update(0x60, turn, AudioCompanionAssistantUpdateHeard, 0, "pick a number");
  prv_send_assistant_update(0x61, turn, AudioCompanionAssistantUpdateAnswer, 0, answer);
  for (int i = 0; i < count; i++) {
    prv_send_assistant_update(0x62, turn, AudioCompanionAssistantUpdateOption, (uint8_t)i,
                              options[i]);
  }
  prv_send_assistant_update(0x63, turn, AudioCompanionAssistantUpdateDone, 0, NULL);
  fake_system_task_callbacks_invoke_pending();
}

PBL_TEST(audio_companion, ptt_watch_says_it_keeps_the_conversation) {
  uint8_t buf[AUDIO_COMPANION_INFO_SIZE];
  size_t length = sizeof(buf);
  audio_companion_fill_info(buf, &length);
  AudioCompanionInfo info;
  memcpy(&info, buf, sizeof(info));
  pbl_test_assert(info.watch_capabilities & AUDIO_COMPANION_CAPABILITY_CONVERSATION);
}

PBL_TEST(audio_companion, ptt_an_answer_while_the_screen_is_closed_is_a_notification) {
  prv_install_fake_notifier();
  prv_ptt_receiver_ready(false);
  audio_companion_assistant_screen_opened(NULL, 0);
  const uint8_t turn = prv_ask_question(40);
  // Left while Muse thinks: nothing is cancelled, and the question waits on.
  audio_companion_assistant_screen_closed();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_ptt_events().cancels, 0);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseWaiting);

  static const char *const options[] = {"Seven", "Twelve"};
  prv_answer(turn, "Which one?", options, 2);
  pbl_test_assert_eq(s_notify_posts, 1);
  pbl_test_assert_eq(s_notified_view.turn, turn);
  pbl_test_assert_str_eq(s_notified_view.answer, "Which one?");
  pbl_test_assert_eq(s_notified_view.option_count, 2);
  pbl_test_assert_str_eq(s_notified_view.options[1], "Twelve");

  // Opening Muse hands it the notification, to show that exchange in the conversation...
  AudioCompanionAssistantMissed missed[4];
  const uint8_t count = audio_companion_assistant_screen_opened(missed, 4);
  pbl_test_assert_eq(count, 1);
  pbl_test_assert_eq(missed[0].id.byte0, 1);
  pbl_test_assert_eq(missed[0].turn, turn);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_notify_removes, 0);
  // ...and once shown there, the notification goes.
  audio_companion_assistant_take_back(missed, count);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_notify_removes, 1);
  pbl_test_assert_eq(s_removed_ids[0].byte0, 1);
  // Nothing is handed over twice.
  audio_companion_assistant_screen_closed();
  pbl_test_assert_eq(audio_companion_assistant_screen_opened(missed, 4), 0);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseDone);
  pbl_test_assert_str_eq(prv_view().answer, "Which one?");
}

PBL_TEST(audio_companion, ptt_an_answer_read_on_screen_is_not_a_notification) {
  prv_install_fake_notifier();
  prv_ptt_receiver_ready(false);
  audio_companion_assistant_screen_opened(NULL, 0);
  const uint8_t turn = prv_ask_question(40);
  prv_answer(turn, "Seven.", NULL, 0);
  pbl_test_assert_eq(s_notify_builds, 0);

  // "Still working" says the answer comes later: no notification for it either.
  audio_companion_assistant_screen_closed();
  s_ptt_next_frame = 0; // each question numbers its frames from 0
  const uint8_t next = prv_ask_question(40);
  prv_send_assistant_update(0x64, next, AudioCompanionAssistantUpdateError,
                            AudioCompanionAssistantErrorStillWorking, NULL);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_notify_builds, 0);
  pbl_test_assert_eq(prv_view().error, AudioCompanionAssistantErrorStillWorking);
}

PBL_TEST(audio_companion, ptt_a_failure_while_closed_is_a_notification_and_then_cleared) {
  prv_install_fake_notifier();
  prv_ptt_receiver_ready(false);
  const uint8_t turn = prv_ask_question(40);
  audio_companion_assistant_screen_closed();
  prv_send_assistant_update(0x64, turn, AudioCompanionAssistantUpdateError,
                            AudioCompanionAssistantErrorNoAnswer, NULL);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_notify_posts, 1);
  pbl_test_assert_eq(s_notified_view.phase, AudioCompanionAssistantPhaseError);

  // Seen once on screen, the failure goes; the next visit starts fresh.
  audio_companion_assistant_screen_opened(NULL, 0);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseError);
  audio_companion_assistant_screen_closed();
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseIdle);
}

//! Answers a first question with "Seven." and starts a second, held past the commit. Returns the
//! first question's turn.
static uint8_t prv_answer_one_and_hold_another(void) {
  const uint8_t first = prv_ask_question(40);
  prv_answer(first, "Seven.", NULL, 0);
  s_ptt_next_frame = 0;
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_UP, AudioCompanionPttTriggerQuickLaunch));
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(20);
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseListening);
  return first;
}

PBL_TEST(audio_companion, ptt_a_hold_that_only_opened_muse_keeps_the_conversation) {
  prv_ptt_receiver_ready(false);
  const uint8_t first = prv_answer_one_and_hold_another();
  // The screen opening on the new question can show the exchange it follows.
  AudioCompanionAssistantView before;
  pbl_test_assert(audio_companion_assistant_get_before(&before));
  pbl_test_assert_eq(before.turn, first);
  pbl_test_assert_str_eq(before.answer, "Seven.");

  // Let go before saying anything: nothing was asked, and the answer is back on screen.
  prv_feed_frames(TEST_PTT_TOO_SHORT_FRAMES - 5);
  audio_companion_ptt_handle_button(BUTTON_ID_UP, false);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_ptt_events().last.detail, AudioCompanionPttCancelTooShort);
  const AudioCompanionAssistantView view = prv_view();
  pbl_test_assert_eq(view.turn, first);
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseDone);
  pbl_test_assert_str_eq(view.answer, "Seven.");
  pbl_test_assert_eq(view.notice, 0);
  pbl_test_assert(!audio_companion_assistant_get_before(&before));
}

PBL_TEST(audio_companion, ptt_a_question_with_no_words_gives_the_conversation_back) {
  prv_ptt_receiver_ready(false);
  const uint8_t first = prv_answer_one_and_hold_another();
  const uint8_t second = prv_view().turn;
  prv_feed_question_frames(60, second);
  audio_companion_ptt_handle_button(BUTTON_ID_UP, false);
  prv_feed_question_frames(TEST_PTT_TAIL_FRAMES, second);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseWaiting);

  // The phone heard no words in it: the exchange before comes back, saying so.
  prv_send_assistant_update(0x66, second, AudioCompanionAssistantUpdateError,
                            AudioCompanionAssistantErrorDidNotCatch, NULL);
  pbl_test_assert_eq(prv_last_ack_status(0x66), AudioCompanionAckStatusOk);
  AudioCompanionAssistantView view = prv_view();
  pbl_test_assert_eq(view.turn, first);
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseDone);
  pbl_test_assert_str_eq(view.answer, "Seven.");
  pbl_test_assert_eq(view.notice, AudioCompanionAssistantErrorDidNotCatch);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);

  // Read once; the next visit shows the conversation without it.
  audio_companion_assistant_screen_opened(NULL, 0);
  audio_companion_assistant_screen_closed();
  view = prv_view();
  pbl_test_assert_str_eq(view.answer, "Seven.");
  pbl_test_assert_eq(view.notice, 0);
}

PBL_TEST(audio_companion, ptt_an_answered_question_lets_the_last_exchange_go) {
  prv_ptt_receiver_ready(false);
  prv_answer_one_and_hold_another();
  const uint8_t second = prv_view().turn;
  prv_feed_question_frames(60, second);
  audio_companion_ptt_handle_button(BUTTON_ID_UP, false);
  prv_feed_question_frames(TEST_PTT_TAIL_FRAMES, second);
  AudioCompanionAssistantView before;
  pbl_test_assert(audio_companion_assistant_get_before(&before));

  prv_answer(second, "Twelve.", NULL, 0);
  pbl_test_assert_str_eq(prv_view().answer, "Twelve.");
  pbl_test_assert(!audio_companion_assistant_get_before(&before));
}

PBL_TEST(audio_companion, ptt_a_failure_is_shown_even_with_a_conversation_before) {
  prv_ptt_receiver_ready(false);
  prv_answer_one_and_hold_another();
  const uint8_t second = prv_view().turn;
  prv_feed_question_frames(60, second);
  audio_companion_ptt_handle_button(BUTTON_ID_UP, false);
  prv_feed_question_frames(TEST_PTT_TAIL_FRAMES, second);

  // A failure the wearer can act on still says so, on its own screen.
  prv_send_assistant_update(0x67, second, AudioCompanionAssistantUpdateError,
                            AudioCompanionAssistantErrorUnreachable, NULL);
  const AudioCompanionAssistantView view = prv_view();
  pbl_test_assert_eq(view.turn, second);
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseError);
  pbl_test_assert_eq(view.error, AudioCompanionAssistantErrorUnreachable);
}

PBL_TEST(audio_companion, ptt_leaving_while_still_holding_abandons_the_question) {
  prv_ptt_receiver_ready(false);
  audio_companion_assistant_screen_opened(NULL, 0);
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(20);
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  prv_feed_question_frames(40, prv_view().turn);

  audio_companion_assistant_screen_closed();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_ptt_events().cancels, 1);
  pbl_test_assert(!s_mic_running);
}

PBL_TEST(audio_companion, ptt_an_option_is_picked_and_waits_for_its_answer) {
  prv_ptt_receiver_ready(false);
  const uint8_t turn = prv_ask_question(40);
  static const char *const options[] = {"Seven", "Twelve"};
  prv_answer(turn, "Which one?", options, 2);
  s_control_count = 0;

  // Not this answer's turn, or an option it doesn't have: nothing goes.
  pbl_test_assert(!audio_companion_assistant_pick((uint8_t)(turn + 1), 0));
  pbl_test_assert(!audio_companion_assistant_pick(turn, 2));
  pbl_test_assert_eq(prv_ptt_events().picks, 0);

  pbl_test_assert(audio_companion_assistant_pick(turn, 1));
  fake_system_task_callbacks_invoke_pending();
  const PttEvents events = prv_ptt_events();
  pbl_test_assert_eq(events.picks, 1);
  pbl_test_assert_eq(events.last.turn, turn);
  pbl_test_assert_eq(events.last.detail, 1);
  AudioCompanionAssistantView view = prv_view();
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseWaiting);
  pbl_test_assert_str_eq(view.heard, "Twelve");
  pbl_test_assert_eq(view.option_count, 0);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);

  // The phone answers on the same turn.
  prv_send_assistant_update(0x65, turn, AudioCompanionAssistantUpdateHeard, 0, "Twelve");
  prv_send_assistant_update(0x66, turn, AudioCompanionAssistantUpdateAnswer, 0, "Correct!");
  prv_send_assistant_update(0x67, turn, AudioCompanionAssistantUpdateDone, 0, NULL);
  view = prv_view();
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseDone);
  pbl_test_assert_str_eq(view.answer, "Correct!");
}

PBL_TEST(audio_companion, ptt_a_pick_needs_the_phone) {
  prv_ptt_receiver_ready(false);
  const uint8_t turn = prv_ask_question(40);
  static const char *const options[] = {"Yes", "No"};
  prv_answer(turn, "Book it?", options, 2);
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!audio_companion_assistant_pick(turn, 0));
  // The answer and its options stay as they were.
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseDone);
  pbl_test_assert_eq(prv_view().option_count, 2);
}

PBL_TEST(audio_companion, ptt_the_phone_begins_a_message_of_its_own) {
  prv_install_fake_notifier();
  prv_ptt_receiver_ready(false);
  // Muse wrote by itself while nothing was going on: a new exchange with no question.
  prv_send_assistant_update(0x68, 200, AudioCompanionAssistantUpdateBegin,
                            AudioCompanionAssistantBeginMessage, NULL);
  pbl_test_assert_eq(prv_last_ack_status(0x68), AudioCompanionAckStatusOk);
  prv_send_assistant_update(0x69, 200, AudioCompanionAssistantUpdateAnswer, 0,
                            "Your 3 PM moved to 4.");
  prv_send_assistant_update(0x6A, 200, AudioCompanionAssistantUpdateDone, 0, NULL);
  fake_system_task_callbacks_invoke_pending();
  AudioCompanionAssistantView view = prv_view();
  pbl_test_assert_eq(view.turn, 200);
  pbl_test_assert(view.from_receiver);
  pbl_test_assert_str_eq(view.heard, "");
  pbl_test_assert_str_eq(view.answer, "Your 3 PM moved to 4.");
  pbl_test_assert_eq(s_notify_posts, 1);

  // The wearer's next question numbers itself after it.
  const uint8_t turn = prv_ask_question(40);
  pbl_test_assert_eq(turn, 201);

  // While that question waits, a late answer to an older one waits too.
  prv_send_assistant_update(0x6B, 202, AudioCompanionAssistantUpdateBegin,
                            AudioCompanionAssistantBeginLateAnswer, "what's the weather");
  pbl_test_assert_eq(prv_last_ack_status(0x6B), AudioCompanionAckStatusBusy);
  pbl_test_assert_eq(prv_view().turn, turn);

  prv_answer(turn, "Done.", NULL, 0);
  prv_send_assistant_update(0x6C, 202, AudioCompanionAssistantUpdateBegin,
                            AudioCompanionAssistantBeginLateAnswer, "what's the weather");
  pbl_test_assert_eq(prv_last_ack_status(0x6C), AudioCompanionAckStatusOk);
  view = prv_view();
  pbl_test_assert_eq(view.turn, 202);
  pbl_test_assert_str_eq(view.heard, "what's the weather");
  pbl_test_assert_eq(view.phase, AudioCompanionAssistantPhaseAnswering);
}

PBL_TEST(audio_companion, ptt_assistant_updates_need_authorization) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_send_assistant_update(0x70, 1, AudioCompanionAssistantUpdateAnswer, 0, "hi");
  pbl_test_assert(prv_last_control_msg(AudioCompanionCtrlMsgIdError));
  pbl_test_assert(!prv_last_control_msg(AudioCompanionCtrlMsgIdAck));
}

// ---- Watch actions (PROTOCOL.md 4.5) ----

static uint8_t s_chosen_action_id;
static WatchActionRequest s_chosen_request;
static int s_choose_calls;
static char s_timer_done_label[64];
static int s_timer_done_calls;
static int s_dismiss_calls;

static void prv_test_choose_handler(uint8_t action_id, const WatchActionRequest *request) {
  s_choose_calls++;
  s_chosen_action_id = action_id;
  s_chosen_request = *request;
}

static void prv_test_timer_done_handler(const char *label) {
  s_timer_done_calls++;
  strncpy(s_timer_done_label, label, sizeof(s_timer_done_label) - 1);
  s_timer_done_label[sizeof(s_timer_done_label) - 1] = '\0';
}

static void prv_test_dismiss_handler(void) {
  s_dismiss_calls++;
}

static char s_notice_text[128];

static void prv_test_notice_handler(const char *text) {
  strncpy(s_notice_text, text, sizeof(s_notice_text) - 1);
  s_notice_text[sizeof(s_notice_text) - 1] = '\0';
}

static void prv_watch_actions_ready(void) {
  prv_ptt_receiver_ready(false);
  s_choose_calls = 0;
  s_timer_done_calls = 0;
  s_native_timer_calls = 0;
  s_dismiss_calls = 0;
  s_timer_done_label[0] = '\0';
  watch_actions_set_ui_handlers(prv_test_choose_handler, prv_test_timer_done_handler,
                                prv_test_dismiss_handler);
  watch_actions_set_notice_handler(prv_test_notice_handler);
  s_notice_text[0] = '\0';
}

static size_t prv_wa_string(uint8_t *out, const char *text) {
  const size_t length = strlen(text);
  out[0] = (uint8_t)length;
  memcpy(out + 1, text, length);
  return 1 + length;
}

static size_t prv_wa_timer(uint8_t *out, uint32_t seconds, const char *label) {
  out[0] = AudioCompanionWatchActionTimer;
  memcpy(out + 1, &seconds, sizeof(seconds));
  return 5 + prv_wa_string(out + 5, label);
}

static void prv_send_watch_action_fragment(uint8_t token, uint8_t action_id, uint8_t flags,
                                           const uint8_t *data, size_t length) {
  uint8_t buf[sizeof(AudioCompanionWatchActionHeader) +
              AUDIO_COMPANION_WATCH_ACTION_FRAGMENT_MAX_BYTES];
  pbl_test_assert(length <= AUDIO_COMPANION_WATCH_ACTION_FRAGMENT_MAX_BYTES);
  const AudioCompanionWatchActionHeader header = {
    .msg_id = AudioCompanionCtrlMsgIdWatchAction,
    .request_token = token,
    .action_id = action_id,
    .flags = flags,
    .length = (uint8_t)length,
  };
  memcpy(buf, &header, sizeof(header));
  memcpy(buf + sizeof(header), data, length);
  prv_send_control(buf, sizeof(header) + length);
}

//! Sends a whole action in fragments, the way the receiver does.
static void prv_send_watch_action(uint8_t action_id, const uint8_t *payload, size_t length) {
  uint8_t token = 0x90;
  size_t offset = 0;
  do {
    const size_t chunk =
        PBL_MIN(length - offset, (size_t)AUDIO_COMPANION_WATCH_ACTION_FRAGMENT_MAX_BYTES);
    const bool more = offset + chunk < length;
    prv_send_watch_action_fragment(token, action_id,
                                   more ? AUDIO_COMPANION_WATCH_ACTION_FLAG_MORE : 0,
                                   payload + offset, chunk);
    pbl_test_assert_eq(prv_last_ack_status(token), AudioCompanionAckStatusOk);
    token++;
    offset += chunk;
  } while (offset < length);
}

static bool prv_last_watch_action_result(AudioCompanionWatchActionResultMsg *out) {
  const CapturedNotification *n = prv_last_control_msg(AudioCompanionCtrlMsgIdWatchActionResult);
  if (!n) {
    return false;
  }
  pbl_test_assert(n->length >= sizeof(*out));
  memcpy(out, n->data, sizeof(*out));
  return true;
}

PBL_TEST(audio_companion, watch_action_timer_is_set_and_rings) {
  prv_watch_actions_ready();
  uint8_t payload[64];
  const size_t length = prv_wa_timer(payload, 90, "");
  prv_send_watch_action(0x11, payload, length);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_native_timer_calls, 0);
  prv_run_launcher_callbacks();
  pbl_test_assert_eq(s_native_timer_calls, 1);
  pbl_test_assert_eq(s_native_timer_request.timers.operation, 1);
  pbl_test_assert_eq(s_native_timer_request.timers.seconds, 90);
  AudioCompanionWatchActionResultMsg result;
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.action_id, 0x11);
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusDone);
  pbl_test_assert_eq(s_timer_done_calls, 0); // The native app owns expiry alerts.
}

PBL_TEST(audio_companion, watch_action_alarm_goes_to_the_alarm_service) {
  prv_watch_actions_ready();
  uint8_t payload[64];
  payload[0] = AudioCompanionWatchActionAlarm;
  payload[1] = 6;
  payload[2] = 45;
  const size_t length = 3 + prv_wa_string(payload + 3, "Flight");
  prv_send_watch_action(0x12, payload, length);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_alarm_hour, 6);
  pbl_test_assert_eq(s_alarm_minute, 45);
  AudioCompanionWatchActionResultMsg result;
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusDone);

  s_alarm_succeeds = false;
  prv_send_watch_action(0x13, payload, length);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.action_id, 0x13);
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusFailed);
}

PBL_TEST(audio_companion, watch_action_choice_is_assembled_and_answered) {
  prv_watch_actions_ready();
  // A question and options long enough to need three fragments.
  uint8_t payload[AUDIO_COMPANION_WATCH_ACTION_PAYLOAD_MAX_BYTES];
  size_t length = 0;
  payload[length++] = AudioCompanionWatchActionChoose;
  const uint16_t timeout = 45;
  memcpy(payload + length, &timeout, sizeof(timeout));
  length += 2;
  length += prv_wa_string(payload + length,
                          "Which of these restaurants near the office should I book a table at "
                          "for Friday evening, for four people?");
  const char *options[] = {
    "The Italian place on Fourth Street, patio seat",
    "The new ramen bar beside the old train station",
    "Sushi again, the one with the long counter seats",
    "The taqueria two blocks north of the office now",
    "The noodle house by the river with the big view",
    "Somewhere else entirely, and I'll pick it later",
  };
  payload[length++] = 6;
  for (int i = 0; i < 6; i++) {
    pbl_test_assert(strlen(options[i]) <= AUDIO_COMPANION_WATCH_ACTION_OPTION_MAX_BYTES);
    length += prv_wa_string(payload + length, options[i]);
  }
  pbl_test_assert(length > 2 * AUDIO_COMPANION_WATCH_ACTION_FRAGMENT_MAX_BYTES);
  prv_send_watch_action(0x21, payload, length);
  fake_system_task_callbacks_invoke_pending();
  prv_run_launcher_callbacks();

  pbl_test_assert_eq(s_choose_calls, 1);
  pbl_test_assert_eq(s_chosen_action_id, 0x21);
  pbl_test_assert_eq(s_chosen_request.choose.count, 6);
  pbl_test_assert_eq(s_chosen_request.choose.timeout_s, 45);
  pbl_test_assert_str_eq(s_chosen_request.choose.options[1], options[1]);
  pbl_test_assert(!prv_last_watch_action_result(&(AudioCompanionWatchActionResultMsg){0}));

  // A second choice while one is showing is turned away, not stacked.
  uint8_t small[32];
  size_t small_length = 0;
  small[small_length++] = AudioCompanionWatchActionChoose;
  memcpy(small + small_length, &timeout, sizeof(timeout));
  small_length += 2;
  small_length += prv_wa_string(small + small_length, "Tea?");
  small[small_length++] = 2;
  small_length += prv_wa_string(small + small_length, "Yes");
  small_length += prv_wa_string(small + small_length, "No");
  prv_send_watch_action_fragment(0x99, 0x22, 0, small, small_length);
  pbl_test_assert_eq(prv_last_ack_status(0x99), AudioCompanionAckStatusBusy);

  watch_actions_choice_result(0x21, AudioCompanionWatchActionStatusDone, 3);
  AudioCompanionWatchActionResultMsg result;
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.action_id, 0x21);
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusDone);
  pbl_test_assert_eq(result.value, 3);
  // Answered once: a second answer for it goes nowhere.
  const uint32_t before = s_control_count;
  watch_actions_choice_result(0x21, AudioCompanionWatchActionStatusDeclined, 0);
  pbl_test_assert_eq(s_control_count, before);
}

PBL_TEST(audio_companion, watch_action_unknown_kind_is_reported_unsupported) {
  prv_watch_actions_ready();
  const uint8_t payload[] = {0x7F, 1, 2, 3};
  prv_send_watch_action(0x31, payload, sizeof(payload));
  fake_system_task_callbacks_invoke_pending();
  AudioCompanionWatchActionResultMsg result;
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.action_id, 0x31);
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusUnsupported);

  const uint8_t malformed[] = {AudioCompanionWatchActionTimer, 0, 0};
  prv_send_watch_action(0x32, malformed, sizeof(malformed));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.action_id, 0x32);
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusFailed);
}

PBL_TEST(audio_companion, watch_action_choice_leaves_with_its_receiver) {
  prv_watch_actions_ready();
  uint8_t small[32];
  size_t length = 0;
  const uint16_t timeout = 30;
  small[length++] = AudioCompanionWatchActionChoose;
  memcpy(small + length, &timeout, sizeof(timeout));
  length += 2;
  length += prv_wa_string(small + length, "Tea?");
  small[length++] = 2;
  length += prv_wa_string(small + length, "Yes");
  length += prv_wa_string(small + length, "No");
  prv_send_watch_action(0x41, small, length);
  fake_system_task_callbacks_invoke_pending();
  prv_run_launcher_callbacks();
  pbl_test_assert_eq(s_choose_calls, 1);

  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  prv_run_launcher_callbacks();
  pbl_test_assert_eq(s_dismiss_calls, 1);
  // Nobody is left to tell.
  const uint32_t before = s_control_count;
  watch_actions_choice_result(0x41, AudioCompanionWatchActionStatusDone, 0);
  pbl_test_assert_eq(s_control_count, before);
}

PBL_TEST(audio_companion, watch_actions_need_authorization) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  uint8_t payload[64];
  const size_t length = prv_wa_timer(payload, 60, "");
  prv_send_watch_action_fragment(0x50, 0x51, 0, payload, length);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(prv_last_control_msg(AudioCompanionCtrlMsgIdError));
  pbl_test_assert(!prv_last_control_msg(AudioCompanionCtrlMsgIdAck));
  pbl_test_assert_eq(s_native_timer_calls, 0);
}

//! The result's text, when it carries one.
static bool prv_last_watch_action_result_text(char *out, size_t out_size) {
  const CapturedNotification *n = prv_last_control_msg(AudioCompanionCtrlMsgIdWatchActionResult);
  if (!n || n->length <= sizeof(AudioCompanionWatchActionResultMsg)) {
    return false;
  }
  const uint8_t length = n->data[sizeof(AudioCompanionWatchActionResultMsg)];
  pbl_test_assert_eq(n->length, sizeof(AudioCompanionWatchActionResultMsg) + 1 + length);
  pbl_test_assert(length < out_size);
  memcpy(out, n->data + sizeof(AudioCompanionWatchActionResultMsg) + 1, length);
  out[length] = '\0';
  return true;
}

static void prv_send_simple_watch_action(uint8_t action_id, const uint8_t *payload, size_t length) {
  prv_send_watch_action(action_id, payload, length);
  fake_system_task_callbacks_invoke_pending();
  prv_run_launcher_callbacks();
}

PBL_TEST(audio_companion, watch_action_music_says_what_is_playing) {
  prv_watch_actions_ready();
  const uint8_t next[] = {AudioCompanionWatchActionMusic, AudioCompanionWatchMusicNext};
  prv_send_simple_watch_action(0x61, next, sizeof(next));
  pbl_test_assert_eq(s_music_command, AudioCompanionWatchMusicNext);
  AudioCompanionWatchActionResultMsg result;
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusDone);
  char text[AUDIO_COMPANION_WATCH_ACTION_RESULT_TEXT_MAX_BYTES + 1];
  pbl_test_assert(prv_last_watch_action_result_text(text, sizeof(text)));
  pbl_test_assert_str_eq(text, "Clair de lune\nDebussy");

  // No player on the other end: said so, with nothing about a track.
  s_music_connected = false;
  const uint8_t play[] = {AudioCompanionWatchActionMusic, AudioCompanionWatchMusicPlay};
  prv_send_simple_watch_action(0x62, play, sizeof(play));
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusFailed);
  pbl_test_assert(!prv_last_watch_action_result_text(text, sizeof(text)));

  const uint8_t bad[] = {AudioCompanionWatchActionMusic, 99};
  prv_send_simple_watch_action(0x63, bad, sizeof(bad));
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusFailed);
}

PBL_TEST(audio_companion, watch_action_quiet_time_turns_itself_off) {
  prv_watch_actions_ready();
  const uint8_t hour[] = {AudioCompanionWatchActionQuietTime, 1, 60, 0};
  prv_send_simple_watch_action(0x64, hour, sizeof(hour));
  pbl_test_assert(s_quiet_time_on);
  AudioCompanionWatchActionResultMsg result;
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusDone);
  // An hour later.
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_quiet_time_on);
}

PBL_TEST(audio_companion, extended_action_payload_validation) {
  WatchActionRequest request;
  uint8_t status;
  uint8_t alarm[] = {13, 1, 0, 6, 45, 1, 0, 4, 0x22, 1, 0, 2};
  pbl_test_assert(watch_actions_parse(alarm, sizeof(alarm), &request, &status));
  pbl_test_assert_eq(request.alarms.days, 0x22);
  alarm[8] = 0;
  pbl_test_assert(!watch_actions_parse(alarm, sizeof(alarm), &request, &status));
  alarm[8] = 0x22;
  alarm[9] = 2;
  pbl_test_assert(!watch_actions_parse(alarm, sizeof(alarm), &request, &status));
  const uint8_t find[] = {16, 0};
  pbl_test_assert(watch_actions_parse(find, sizeof(find), &request, &status));
  const uint8_t status_query[] = {14, 0, 99};
  pbl_test_assert(!watch_actions_parse(status_query, sizeof(status_query), &request, &status));
}

PBL_TEST(audio_companion, quiet_expiry_preserves_a_later_manual_choice) {
  prv_watch_actions_ready();
  const uint8_t hour[] = {AudioCompanionWatchActionQuietTime, 1, 60, 0};
  prv_send_simple_watch_action(0x64, hour, sizeof(hour));
  pbl_test_assert(watch_actions_quiet_until() > 0);
  // Even choosing On again means the wearer replaced the temporary choice.
  watch_actions_set_quiet_time(true);
  pbl_test_assert_eq(watch_actions_quiet_until(), 0);
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_quiet_time_on);
}

PBL_TEST(audio_companion, watch_action_opens_an_app_by_name) {
  prv_watch_actions_ready();
  uint8_t payload[16];
  payload[0] = AudioCompanionWatchActionLaunchApp;
  const size_t length = 1 + prv_wa_string(payload + 1, "work");
  prv_send_simple_watch_action(0x65, payload, length);
  pbl_test_assert_str_eq(s_launched_app, "Workout");
  char text[AUDIO_COMPANION_WATCH_ACTION_RESULT_TEXT_MAX_BYTES + 1];
  pbl_test_assert(prv_last_watch_action_result_text(text, sizeof(text)));
  pbl_test_assert_str_eq(text, "Workout");

  const size_t other = 1 + prv_wa_string(payload + 1, "zzz");
  prv_send_simple_watch_action(0x66, payload, other);
  AudioCompanionWatchActionResultMsg result;
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusFailed);
}

PBL_TEST(audio_companion, watch_action_notice_is_shown) {
  prv_watch_actions_ready();
  uint8_t payload[128];
  payload[0] = AudioCompanionWatchActionNotice;
  const size_t length =
      1 + prv_wa_string(payload + 1, "Open Pebble Audio on your iPhone to give it access.");
  prv_send_simple_watch_action(0x6A, payload, length);
  pbl_test_assert_str_eq(s_notice_text, "Open Pebble Audio on your iPhone to give it access.");
  AudioCompanionWatchActionResultMsg result;
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusDone);
}

PBL_TEST(audio_companion, watch_action_find_and_health) {
  prv_watch_actions_ready();
  const uint8_t find[] = {AudioCompanionWatchActionFindWatch, 200};
  prv_send_simple_watch_action(0x67, find, sizeof(find));
  pbl_test_assert_eq(s_find_seconds, AUDIO_COMPANION_WATCH_ACTION_FIND_MAX_SECONDS);

  const uint8_t steps[] = {AudioCompanionWatchActionHealth, AudioCompanionWatchHealthSteps, 3};
  prv_send_simple_watch_action(0x68, steps, sizeof(steps));
  char text[AUDIO_COMPANION_WATCH_ACTION_RESULT_TEXT_MAX_BYTES + 1];
  pbl_test_assert(prv_last_watch_action_result_text(text, sizeof(text)));
  pbl_test_assert_str_eq(text, "8231,10422,-1");

  const uint8_t sleep[] = {
    AudioCompanionWatchActionHealth, AudioCompanionWatchHealthSleepSeconds, 1
  };
  prv_send_simple_watch_action(0x69, sleep, sizeof(sleep));
  AudioCompanionWatchActionResultMsg result;
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusFailed);

  // Heart rate: off says so, and each day's comes from the minute history.
  const uint8_t heart[] = {AudioCompanionWatchActionHealth, AudioCompanionWatchHealthHeartRate, 1};
  prv_send_simple_watch_action(0x6A, heart, sizeof(heart));
  pbl_test_assert(prv_last_watch_action_result(&result));
  pbl_test_assert_eq(result.status, AudioCompanionWatchActionStatusFailed);
  pbl_test_assert(prv_last_watch_action_result_text(text, sizeof(text)));
  pbl_test_assert_str_eq(text, AUDIO_COMPANION_WATCH_HEALTH_HEART_RATE_OFF);
  const uint8_t daily[] = {
    AudioCompanionWatchActionHealth, AudioCompanionWatchHealthHeartRateDaily, 2
  };
  prv_send_simple_watch_action(0x6B, daily, sizeof(daily));
  pbl_test_assert_eq(s_heart_rate_days, 2);
  pbl_test_assert(prv_last_watch_action_result_text(text, sizeof(text)));
  pbl_test_assert_str_eq(text, "72/55/140,-1");
}
#else
// Push-to-talk is compiled out of this build; test_audio_companion_ptt runs these for real.
#define PTT_ONLY(name)                      \
  void test_audio_companion__##name(void) { \
  }
PTT_ONLY(watch_action_music_says_what_is_playing)
PTT_ONLY(watch_action_quiet_time_turns_itself_off)
PTT_ONLY(quiet_expiry_preserves_a_later_manual_choice)
PTT_ONLY(extended_action_payload_validation)
PTT_ONLY(watch_action_opens_an_app_by_name)
PTT_ONLY(watch_action_find_and_health)
PTT_ONLY(watch_action_notice_is_shown)
PTT_ONLY(ptt_a_short_press_sends_nothing_and_stops_the_mic)
PTT_ONLY(ptt_a_question_goes_out_whole_and_never_into_the_recording)
PTT_ONLY(ptt_the_longest_pre_roll_fits_at_the_real_frame_size)
PTT_ONLY(ptt_with_recording_on_both_hear_and_the_mic_stays_on)
PTT_ONLY(ptt_releasing_right_after_the_commit_cancels)
PTT_ONLY(ptt_a_hold_that_is_never_confirmed_lets_the_mic_go)
PTT_ONLY(ptt_the_question_ends_itself_at_the_limit)
PTT_ONLY(ptt_needs_a_receiver)
PTT_ONLY(ptt_losing_the_phone_mid_question_says_so)
PTT_ONLY(ptt_the_critical_runlevels_still_win)
PTT_ONLY(ptt_a_low_battery_pause_does_not_stop_a_question)
PTT_ONLY(ptt_the_answer_reaches_the_screen)
PTT_ONLY(ptt_no_word_from_the_phone_ends_as_no_answer)
PTT_ONLY(ptt_assistant_updates_need_authorization)
PTT_ONLY(ptt_watch_says_it_keeps_the_conversation)
PTT_ONLY(ptt_an_answer_while_the_screen_is_closed_is_a_notification)
PTT_ONLY(ptt_an_answer_read_on_screen_is_not_a_notification)
PTT_ONLY(ptt_a_failure_while_closed_is_a_notification_and_then_cleared)
PTT_ONLY(ptt_a_hold_that_only_opened_muse_keeps_the_conversation)
PTT_ONLY(ptt_a_question_with_no_words_gives_the_conversation_back)
PTT_ONLY(ptt_an_answered_question_lets_the_last_exchange_go)
PTT_ONLY(ptt_a_failure_is_shown_even_with_a_conversation_before)
PTT_ONLY(ptt_leaving_while_still_holding_abandons_the_question)
PTT_ONLY(ptt_an_option_is_picked_and_waits_for_its_answer)
PTT_ONLY(ptt_a_pick_needs_the_phone)
PTT_ONLY(ptt_the_phone_begins_a_message_of_its_own)
PTT_ONLY(watch_action_timer_is_set_and_rings)
PTT_ONLY(watch_action_alarm_goes_to_the_alarm_service)
PTT_ONLY(watch_action_choice_is_assembled_and_answered)
PTT_ONLY(watch_action_unknown_kind_is_reported_unsupported)
PTT_ONLY(watch_action_choice_leaves_with_its_receiver)
PTT_ONLY(watch_actions_need_authorization)
#endif // CONFIG_SERVICE_AUDIO_COMPANION_PTT

PBL_TEST(audio_companion, alarm_management_payload_validation) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  WatchActionRequest request;
  uint8_t status;
  uint8_t payload[] = {10, 1, 0, 11, 18, 1, 1};
  pbl_test_assert(watch_actions_parse(payload, sizeof(payload), &request, &status));
  pbl_test_assert_eq(request.alarms.smart, 1);
  pbl_test_assert(!watch_actions_parse(payload, sizeof(payload) - 1, &request, &status));
  payload[3] = 24;
  pbl_test_assert(!watch_actions_parse(payload, sizeof(payload), &request, &status));
  payload[1] = 2;
  payload[3] = 255;
  pbl_test_assert(watch_actions_parse(payload, sizeof(payload), &request, &status));
  payload[5] = 2;
  pbl_test_assert(!watch_actions_parse(payload, sizeof(payload), &request, &status));
#endif
}

PBL_TEST(audio_companion, timer_management_payload_validation) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  WatchActionRequest request;
  uint8_t status;
  uint8_t payload[] = {12, 1, 0, 0, 0, 0, 60, 0, 0, 0, 0, 0};
  pbl_test_assert(watch_actions_parse(payload, sizeof(payload), &request, &status));
  pbl_test_assert(!watch_actions_parse(payload, sizeof(payload) - 1, &request, &status));
  payload[1] = 5;
  pbl_test_assert(!watch_actions_parse(payload, sizeof(payload), &request, &status));
  payload[2] = 1;
  pbl_test_assert(watch_actions_parse(payload, sizeof(payload), &request, &status));
  payload[6] = 0;
  pbl_test_assert(!watch_actions_parse(payload, sizeof(payload), &request, &status));
  payload[10] = 1;
  pbl_test_assert(watch_actions_parse(payload, sizeof(payload), &request, &status));
  payload[10] = 2;
  pbl_test_assert(!watch_actions_parse(payload, sizeof(payload), &request, &status));
#endif
}

// A question is a foreground use of the mic: apps are refused while it is asked, as they would be
// by any other owner, and dictation still wins.
PBL_TEST(audio_companion, ptt_a_question_holds_the_mic_against_apps) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  prv_ptt_receiver_ready(true);
  pbl_test_assert(!mic_manager_is_busy());

  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(mic_manager_is_busy());
  pbl_test_assert(!prv_other_takes_mic(MicClientAppCapture));
  pbl_test_assert(!mic_manager_reserve(MicClientAppStream));
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);

  audio_companion_ptt_handle_button(BUTTON_ID_SELECT, false);
  fake_system_task_callbacks_invoke_pending();
  // Recording carries on, and is the app's to take again
  pbl_test_assert(s_mic_running);
  pbl_test_assert(!mic_manager_is_busy());
  pbl_test_assert(prv_other_takes_mic(MicClientAppCapture));
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedConflict);
  mic_manager_release(MicClientAppCapture);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
#endif
}

PBL_TEST(audio_companion, ptt_dictation_ends_a_question) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  prv_ptt_receiver_ready(false);
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(20);
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();

  mic_manager_set_dictation_active(true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(prv_view().phase, AudioCompanionAssistantPhaseError);
  pbl_test_assert_eq(prv_view().error, AUDIO_COMPANION_ASSISTANT_ERROR_MIC_UNAVAILABLE);
  // The hold went with the question
  mic_manager_set_dictation_active(false);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!mic_manager_is_busy());
#endif
}

//! Runs the drain timer until it stops itself (at most 200 slices).
static uint32_t prv_run_drain_until_idle(void) {
  uint32_t slices = 0;
  while (slices < 200 && stub_new_timer_fire(audio_companion_test_get_drain_timer())) {
    fake_system_task_callbacks_invoke_pending();
    slices++;
  }
  return slices;
}

// ---- Recording after boot ----

static void prv_send_receiver_options(uint8_t token, uint32_t features, uint16_t max_hold_seconds);

#define TEST_ALL_RECEIVER_FEATURES \
  (AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS | AUDIO_COMPANION_RECEIVER_FEATURE_STREAM_TIME)

//! @param todays_app whether the receiver is today's app, which asks for everything (and so places
//!                   audio by STREAM_TIME), or one from before RECEIVER_OPTIONS
static void prv_start_recording_after_boot_for(bool todays_app) {
  audio_companion_handle_prefs_loaded();
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  if (todays_app) {
    prv_send_receiver_options(0x30, TEST_ALL_RECEIVER_FEATURES, 0);
  }
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

static void prv_start_recording_after_boot(void) {
  prv_start_recording_after_boot_for(true);
}

static bool prv_spool_is_external(void) {
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  return stats.external;
}

// ---- External RAM trial (memory_trial.h) ----
//
// The trial rides on capture and must never be able to change it. Its own behaviour is covered in
// test_audio_companion_memory_trial.c; these pin where the service drives it, in the build that
// has it (test_audio_companion_ptt).

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
#define TRIAL_WARMUP_FRAMES (30 * 50)

//! Recording to today's app, and the wearer switches the trial on.
static void prv_start_recording_with_the_trial_on(void) {
  prv_start_recording_after_boot();
  audio_companion_memory_trial_set_enabled(true);
}

static AudioCompanionMemoryTrialState prv_trial_state(void) {
  AudioCompanionMemoryTrialStatus status;
  audio_companion_memory_trial_get_status(&status);
  return status.state;
}
#endif

PBL_TEST(audio_companion, memory_trial_is_off_until_switched_on) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  // The spool has the memory; the trial takes none of it.
  prv_start_recording_after_boot();
  prv_feed_frames(TRIAL_WARMUP_FRAMES * 2);
  pbl_test_assert(prv_spool_is_external());
  AudioCompanionMemoryTrialStatus status;
  audio_companion_memory_trial_get_status(&status);
  pbl_test_assert_eq(status.state, AudioCompanionMemoryTrialStateOff);
  pbl_test_assert_eq(status.sessions, 0);
  pbl_test_assert(status.written_bytes == 0);
#endif
}

PBL_TEST(audio_companion, memory_trial_writes_its_ring_only_while_recording) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  // The spool has the memory from the start of the stream; the ring is the trial's own.
  prv_start_recording_with_the_trial_on();
  pbl_test_assert_eq(prv_trial_state(), AudioCompanionMemoryTrialStateWaiting);

  // Thirty seconds of spooled audio in, it starts writing at the spool's rate.
  prv_feed_frames(TRIAL_WARMUP_FRAMES - 1);
  pbl_test_assert_eq(prv_trial_state(), AudioCompanionMemoryTrialStateWaiting);
  prv_feed_frames(1);
  pbl_test_assert_eq(prv_trial_state(), AudioCompanionMemoryTrialStateRunning);
  prv_feed_frames(100);
  AudioCompanionMemoryTrialStatus status;
  audio_companion_memory_trial_get_status(&status);
  pbl_test_assert(status.written_bytes > 0);
  pbl_test_assert_eq(status.bad_words, 0);

  // Recording switched off: the ring stops at once; the stream ends once its last frames are out,
  // and then nothing is left using the memory.
  audio_companion_set_enabled(false);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(prv_trial_state(), AudioCompanionMemoryTrialStateWaiting);
  prv_run_drain_until_idle();
  pbl_test_assert(!fake_ram_in_use());
#endif
}

PBL_TEST(audio_companion, memory_trial_lets_go_when_another_client_takes_the_mic) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  prv_start_recording_with_the_trial_on();
  prv_feed_frames(TRIAL_WARMUP_FRAMES);
  pbl_test_assert_eq(prv_trial_state(), AudioCompanionMemoryTrialStateRunning);

  audio_companion_mic_conflict_begin();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(prv_trial_state(), AudioCompanionMemoryTrialStateWaiting);
  // The spool still holds audio the phone has not confirmed, so the memory itself stays on.
  pbl_test_assert(fake_ram_in_use());
#endif
}

PBL_TEST(audio_companion, memory_trial_does_not_write_frames_skipped_as_silence) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  s_pref_silence_mode = AudioCompanionSilenceModeAggressive;
  prv_start_recording_with_the_trial_on();
  // Loud at the detector, so every frame is spooled and the trial gets its thirty seconds.
  prv_feed_frames_at_level(900, TRIAL_WARMUP_FRAMES);
  AudioCompanionMemoryTrialStatus before;
  audio_companion_memory_trial_get_status(&before);
  pbl_test_assert_eq(before.state, AudioCompanionMemoryTrialStateRunning);

  // Twenty seconds of quiet: the detector's window is spooled, and the rest is skipped. What is
  // skipped never reaches the spool, so it is not the trial's to write either.
  const uint32_t quiet_frames = 20 * 50;
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, quiet_frames);
  AudioCompanionDiagnostics diag;
  audio_companion_get_diagnostics(&diag);
  pbl_test_assert(diag.suppressed_silence_frames > 0);
  pbl_test_assert(diag.suppressed_silence_frames < quiet_frames);
  AudioCompanionMemoryTrialStatus after;
  audio_companion_memory_trial_get_status(&after);
  // The suite's encoder makes 4-byte frames: with the spool's 14-byte header, five words each.
  const uint64_t spooled_frames = quiet_frames - diag.suppressed_silence_frames;
  pbl_test_assert(after.written_bytes - before.written_bytes ==
                  spooled_frames * 5 * sizeof(uint32_t));
  pbl_test_assert_eq(after.bad_words, 0);
#endif
}

PBL_TEST(audio_companion, memory_trial_stays_off_after_a_fault_restart) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  // The trial was on, and the watch then restarted on a fault.
  s_trial_record = (AudioCompanionMemoryTrialRecord){
    .version = AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION,
    .switch_state = AudioCompanionMemoryTrialSwitchOn,
    .armed_error_reboots = 0,
  };
  s_trial_record_present = true;
  s_last_reboot_reason = RebootReasonCode_Watchdog;
  s_last_reboot_reason_full.code = RebootReasonCode_Watchdog;

  // Neither the trial nor, in this first hour, the spool takes the memory.
  prv_start_recording_after_boot();
  pbl_test_assert_eq(s_trial_record.switch_state, AudioCompanionMemoryTrialSwitchStoppedAfterFault);
  prv_feed_frames(TRIAL_WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(s_fake_ram_state.power_cycles, 0);
  AudioCompanionMemoryTrialStatus status;
  audio_companion_memory_trial_get_status(&status);
  pbl_test_assert_eq(status.state, AudioCompanionMemoryTrialStateStoppedAfterFault);
  // The recording itself carried on.
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_data_count > 0);
#endif
}

PBL_TEST(audio_companion, memory_that_will_not_power_does_not_touch_the_recording) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  fake_ram_set_get_result(-5);
  prv_start_recording_with_the_trial_on();
  const uint32_t sent_before = s_data_count;
  prv_feed_frames(TRIAL_WARMUP_FRAMES + 200);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(s_mic_running);
  pbl_test_assert(s_data_count > sent_before);
  AudioCompanionDiagnostics diag;
  audio_companion_get_diagnostics(&diag);
  pbl_test_assert_eq(diag.captured_frames, TRIAL_WARMUP_FRAMES + 200);
  pbl_test_assert_eq(diag.dropped_overflow_frames, 0);
#endif
}

// ---- Presence ----

static void prv_send_presence_request(uint8_t token, uint8_t mode) {
  const uint8_t request[] = {AudioCompanionCtrlMsgIdPresenceRequest, token, mode};
  prv_send_control(request, sizeof(request));
}

static bool prv_presence_is_sent(AudioCompanionPresenceReason reason) {
  const uint32_t before = s_control_count;
  const AudioCompanionWatchPresenceMsg msg = {.reason = reason, .battery_percent = 64};
  pbl_test_assert(audio_companion_send_watch_presence(&msg));
  if (s_control_count == before) {
    return false;
  }
  const CapturedNotification *sent = prv_last_control_msg(AudioCompanionCtrlMsgIdWatchPresence);
  pbl_test_assert(sent);
  pbl_test_assert_eq(sent->length, sizeof(msg));
  pbl_test_assert_eq(sent->data[1], AUDIO_COMPANION_WATCH_PRESENCE_VERSION);
  pbl_test_assert_eq(sent->data[2], reason);
  return true;
}

PBL_TEST(audio_companion, presence_changes_go_only_to_a_session_that_asked_for_them) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_send_presence_request(0x50, AudioCompanionPresenceModeWithChanges);
  pbl_test_assert(prv_last_control_msg(AudioCompanionCtrlMsgIdError)); // not authorized yet
  pbl_test_assert_eq(s_presence_requests, 0);

  prv_authenticate();
  pbl_test_assert(!prv_presence_is_sent(AudioCompanionPresenceReasonMotion));

  prv_send_presence_request(0x51, AudioCompanionPresenceModeOnce);
  pbl_test_assert_eq(s_presence_requests, 1);
  pbl_test_assert(prv_presence_is_sent(AudioCompanionPresenceReasonRequested));
  pbl_test_assert(!prv_presence_is_sent(AudioCompanionPresenceReasonMotion));

  prv_send_presence_request(0x52, AudioCompanionPresenceModeWithChanges);
  pbl_test_assert(prv_presence_is_sent(AudioCompanionPresenceReasonMotion));
  prv_send_presence_request(0x53, AudioCompanionPresenceModeOnce);
  pbl_test_assert(prv_presence_is_sent(AudioCompanionPresenceReasonMotion));
  prv_send_presence_request(0x54, AudioCompanionPresenceModeStopChanges);
  pbl_test_assert_eq(s_presence_requests, 4);
  pbl_test_assert(!prv_presence_is_sent(AudioCompanionPresenceReasonMotion));

  // A mode this watch does not know is refused, and changes nothing.
  prv_send_presence_request(0x55, 3);
  const CapturedNotification *ack = prv_last_control_msg(AudioCompanionCtrlMsgIdAck);
  pbl_test_assert_eq(ack->data[1], 0x55);
  pbl_test_assert_eq(ack->data[2], AudioCompanionAckStatusRejected);
  pbl_test_assert_eq(s_presence_requests, 4);
}

PBL_TEST(audio_companion, presence_changes_end_with_the_session) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_send_presence_request(0x51, AudioCompanionPresenceModeWithChanges);
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!prv_presence_is_sent(AudioCompanionPresenceReasonMotion));
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert(!prv_presence_is_sent(AudioCompanionPresenceReasonMotion));
}

// ---- Receiver options and watch statistics ----

static void prv_send_receiver_options(uint8_t token, uint32_t features, uint16_t max_hold_seconds) {
  const AudioCompanionReceiverOptionsMsg options = {
    .msg_id = AudioCompanionCtrlMsgIdReceiverOptions,
    .request_token = token,
    .features = features,
    .max_hold_seconds = max_hold_seconds,
  };
  prv_send_control((const uint8_t *)&options, sizeof(options));
}

static uint32_t prv_count_control_msgs(uint8_t msg_id) {
  uint32_t count = 0;
  for (uint32_t i = 0; i < s_control_count; i++) {
    if (s_control_notifications[i].length > 0 && s_control_notifications[i].data[0] == msg_id) {
      count++;
    }
  }
  return count;
}

static AudioCompanionWatchStatsMsg prv_last_watch_stats(void) {
  const CapturedNotification *sent = prv_last_control_msg(AudioCompanionCtrlMsgIdWatchStats);
  pbl_test_assert(sent);
  pbl_test_assert_eq(sent->length, sizeof(AudioCompanionWatchStatsMsg));
  AudioCompanionWatchStatsMsg stats;
  memcpy(&stats, sent->data, sizeof(stats));
  pbl_test_assert_eq(stats.stats_version, AUDIO_COMPANION_WATCH_STATS_VERSION);
  return stats;
}

PBL_TEST(audio_companion, info_says_receiver_options_are_understood) {
  uint8_t buf[AUDIO_COMPANION_INFO_SIZE];
  size_t length = sizeof(buf);
  audio_companion_fill_info(buf, &length);
  AudioCompanionInfo info;
  memcpy(&info, buf, sizeof(info));
  pbl_test_assert(info.watch_capabilities & AUDIO_COMPANION_CAPABILITY_RECEIVER_OPTIONS);
}

PBL_TEST(audio_companion, receiver_options_need_an_authorized_session) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  pbl_test_assert(prv_last_control_msg(AudioCompanionCtrlMsgIdError));
  pbl_test_assert(!prv_last_control_msg(AudioCompanionCtrlMsgIdWatchStats));
}

// ---- Audio lost to a busy watch ----

//! One more frame, `lost` samples of audio after the one before.
static void prv_feed_after_loss(uint32_t lost, uint32_t amplitude) {
  s_lost_before_frame = lost;
  prv_feed_frame_at_level(amplitude);
  s_lost_before_frame = 0;
  fake_system_task_callbacks_invoke_pending();
}

//! The gaps sent so far, in order.
static uint32_t prv_sent_gaps(AudioCompanionStreamGapMsg *gaps, uint32_t max) {
  uint32_t count = 0;
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].data[0] == AudioCompanionDataMsgIdStreamGap) {
      pbl_test_assert(count < max);
      memcpy(&gaps[count++], s_data_notifications[i].data, sizeof(*gaps));
    }
  }
  return count;
}

PBL_TEST(audio_companion, audio_lost_to_a_busy_watch_is_a_gap_where_it_happened) {
  prv_start_recording_after_boot();
  prv_feed_frames(10);
  prv_feed_after_loss(3 * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES, 900);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  AudioCompanionStreamGapMsg gaps[4];
  pbl_test_assert_eq(prv_sent_gaps(gaps, 4), 1);
  pbl_test_assert_eq(gaps[0].reason, AudioCompanionGapReasonWatchBusy);
  pbl_test_assert_eq(gaps[0].first_missing_sequence, 10);
  pbl_test_assert_eq(gaps[0].missing_frame_count, 3);
  pbl_test_assert_eq(gaps[0].first_missing_sample_index,
                     10 * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES);
}

PBL_TEST(audio_companion, a_busy_stretch_is_a_few_gaps_that_add_up_to_what_it_lost) {
  prv_start_recording_after_boot();
  prv_feed_frames(1);
  // Two and a half frames lost before every one that is kept, for a minute
  const uint32_t lost = AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES * 5 / 2;
  AudioCompanionStreamGapMsg gaps[4];
  uint32_t reported = 0;
  uint32_t count = 0;
  for (int second = 0; second < 60; second++) {
    for (int i = 0; i < 14; i++) {
      prv_feed_after_loss(lost, 900);
    }
    prv_send_receiver_health(0x40 + second);
    prv_run_drain_until_idle();
    const uint32_t sent = prv_sent_gaps(gaps, 4);
    for (uint32_t i = 0; i < sent; i++) {
      pbl_test_assert_eq(gaps[i].reason, AudioCompanionGapReasonWatchBusy);
      reported += gaps[i].missing_frame_count;
    }
    count += sent;
    s_data_count = 0;
    s_control_count = 0;
    s_uptime_seconds += 1;
  }
  pbl_test_assert_eq(count, 2);
  // It is over. What is left comes with the first frame half a minute after the last report.
  s_uptime_seconds += 1;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  pbl_test_assert_eq(prv_sent_gaps(gaps, 4), 1);
  pbl_test_assert_eq(reported + gaps[0].missing_frame_count, 60 * 14 * 5 / 2);
}

PBL_TEST(audio_companion, audio_lost_to_a_busy_watch_is_reported_before_a_pause) {
  prv_start_recording_after_boot();
  prv_feed_frames(10);
  prv_feed_after_loss(2 * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES, 900);
  prv_feed_after_loss(3 * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES, 900); // too soon for a second gap
  uint8_t buf[sizeof(AudioCompanionPauseRequestMsg)];
  size_t length = 0;
  prv_build_pause(buf, &length, 0x44, AudioCompanionPauseReasonPolicy);
  prv_send_control(buf, length);
  prv_run_drain_until_idle();
  AudioCompanionStreamGapMsg gaps[4];
  pbl_test_assert_eq(prv_sent_gaps(gaps, 4), 2);
  pbl_test_assert_eq(gaps[1].reason, AudioCompanionGapReasonWatchBusy);
  pbl_test_assert_eq(gaps[1].first_missing_sequence, 14);
  pbl_test_assert_eq(gaps[1].missing_frame_count, 3);
}

PBL_TEST(audio_companion, audio_lost_in_a_quiet_stretch_does_not_break_it_up) {
  prv_start_capture_with_mode(AudioCompanionSilenceModeLight);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES + 10);
  pbl_test_assert(prv_diag().silence_suppressing);
  const uint32_t runs = prv_diag().silence_runs;
  prv_feed_after_loss(4 * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES, TEST_QUIET_LEVEL);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 10);
  pbl_test_assert(prv_diag().silence_suppressing);
  pbl_test_assert_eq(prv_diag().silence_runs, runs);
  s_data_count = 0;
  prv_feed_frames_at_level(900, TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  AudioCompanionStreamGapMsg gaps[4];
  pbl_test_assert_eq(prv_sent_gaps(gaps, 4), 2);
  pbl_test_assert_eq(gaps[0].reason, AudioCompanionGapReasonSilenceSuppressed);
  pbl_test_assert_eq(gaps[1].reason, AudioCompanionGapReasonWatchBusy);
  pbl_test_assert_eq(gaps[1].missing_frame_count, 4);
  pbl_test_assert_eq(gaps[1].first_missing_sequence,
                     gaps[0].first_missing_sequence + gaps[0].missing_frame_count);
}

PBL_TEST(audio_companion, watch_stats_are_only_for_a_receiver_that_asked) {
  // An app from before this message never hears one, however long it streams.
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  for (int i = 0; i < 4; i++) {
    s_uptime_seconds += 400;
    prv_send_receiver_health(0x40 + i); // keeps the session alive across the jump
    prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  }
  pbl_test_assert(s_data_count > 0);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 0);
}

PBL_TEST(audio_companion, asking_for_watch_stats_gets_the_first_at_once) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  s_mic_drop_stats = (struct mic_source_drop_stats){.dropped_ms = 120, .xruns = 2};
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  s_battery_state = (BatteryChargeState){.charge_percent = 64};
  s_uptime_seconds = 5000;
  prv_send_receiver_health(0x30);

  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  const CapturedNotification *ack = prv_last_control_msg(AudioCompanionCtrlMsgIdAck);
  pbl_test_assert(ack && ack->data[1] == 0x31 && ack->data[2] == AudioCompanionAckStatusOk);

  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 1);
  const AudioCompanionWatchStatsMsg stats = prv_last_watch_stats();
  pbl_test_assert_eq(stats.reason, AudioCompanionWatchStatsReasonSessionStart);
  pbl_test_assert_eq(stats.uptime_s, 5000);
  pbl_test_assert_eq(stats.captured_frames, TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(stats.sent_frames, TEST_DRAIN_PUSH_FRAMES);
  // Sent, not yet checkpointed.
  pbl_test_assert_eq(stats.spool_frames_queued, TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(stats.spool_frames_unsent, 0);
  pbl_test_assert_eq(stats.mic_queue_dropped_ms, 120);
  pbl_test_assert_eq(stats.mic_overruns, 2);
  pbl_test_assert_eq(stats.battery_percent, 64);
  pbl_test_assert(stats.flags & AUDIO_COMPANION_WATCH_STATS_FLAG_CAPTURING);
  pbl_test_assert(!(stats.flags & AUDIO_COMPANION_WATCH_STATS_FLAG_SPOOL_EXTERNAL));
  pbl_test_assert(stats.spool_capacity_bytes > 0);
  pbl_test_assert_eq(stats.reserved, 0);
}

PBL_TEST(audio_companion, watch_stats_ride_with_audio_no_more_than_every_five_minutes) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 1);

  // Audio going out inside the five minutes carries no more of them.
  s_uptime_seconds += 299;
  prv_send_receiver_health(0x32);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 1);

  // Time alone sends nothing: it has to ride with audio, when the receiver is awake anyway.
  s_uptime_seconds += 2;
  prv_send_receiver_health(0x33);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 1);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 2);
  pbl_test_assert_eq(prv_last_watch_stats().reason, AudioCompanionWatchStatsReasonPeriodic);

  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 2);
}

PBL_TEST(audio_companion, watch_stats_say_when_capture_stopped) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  s_uptime_seconds += 301;
  prv_send_receiver_health(0x32);

  s_battery_state = (BatteryChargeState){.charge_percent = 5};
  s_battery_subscriber->fn(nullptr, s_battery_subscriber->context);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 2);
  const AudioCompanionWatchStatsMsg stats = prv_last_watch_stats();
  pbl_test_assert_eq(stats.reason, AudioCompanionWatchStatsReasonCaptureStopped);
  pbl_test_assert(!(stats.flags & AUDIO_COMPANION_WATCH_STATS_FLAG_CAPTURING));
  pbl_test_assert_eq(stats.battery_percent, 5);
}

PBL_TEST(audio_companion, receiver_options_end_with_the_session) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 1);

  // The link drops and comes back. The app there may be another build: nothing is assumed.
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  prv_subscribe(true, true);
  prv_authenticate();
  s_uptime_seconds += 400;
  prv_send_receiver_health(0x32);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 1);

  // Unsubscribing from control ends them too.
  prv_send_receiver_options(0x33, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 2);
  prv_subscribe(true, false);
  prv_subscribe(true, true);
  s_uptime_seconds += 400;
  prv_send_receiver_health(0x34);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 2);
}

// ---- Where the spool keeps its audio ----

static void prv_low_battery(uint8_t percent) {
  s_battery_state = (BatteryChargeState){.charge_percent = percent};
  s_battery_subscriber->fn(nullptr, s_battery_subscriber->context);
  fake_system_task_callbacks_invoke_pending();
}

static void prv_checkpoint_through(uint8_t token, uint32_t sequence) {
  uint8_t buf[sizeof(AudioCompanionCheckpointMsg)];
  size_t length = 0;
  prv_build_checkpoint(buf, &length, token, prv_current_stream_id(), sequence);
  prv_send_control(buf, length);
}

PBL_TEST(audio_companion, spool_needs_no_memory_trial) {
  // The trial stopped itself after a fault some boots ago and was never switched back on. The
  // spool used to ride on its switch; it takes the memory all the same.
  s_trial_record = (AudioCompanionMemoryTrialRecord){
    .version = AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION,
    .switch_state = AudioCompanionMemoryTrialSwitchStoppedAfterFault,
  };
  s_trial_record_present = true;
  prv_start_recording_after_boot();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  pbl_test_assert_eq(prv_trial_state(), AudioCompanionMemoryTrialStateStoppedAfterFault);
#endif
  pbl_test_assert(prv_spool_is_external());
  pbl_test_assert(fake_ram_in_use());
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(prv_spool_is_external());
  AudioCompanionDiagnostics diag;
  audio_companion_get_diagnostics(&diag);
  pbl_test_assert_eq(diag.sent_frames, TEST_DRAIN_PUSH_FRAMES);
}

//! One slice of audio goes out and the receiver confirms all of it, leaving the spool empty.
static void prv_send_and_confirm_a_slice(uint8_t token) {
  AudioCompanionDiagnostics diag;
  audio_companion_get_diagnostics(&diag);
  prv_send_receiver_health(token); // keeps the session alive across a jump in time
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_checkpoint_through((uint8_t)(token + 0x20),
                         diag.captured_frames + TEST_DRAIN_PUSH_FRAMES - 1);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.frames_queued, 0);
}

PBL_TEST(audio_companion, spool_waits_an_hour_for_the_memory_after_a_fault_restart) {
  // A fault in the memory's driver restarts the watch; at most once an hour.
  s_last_reboot_reason = RebootReasonCode_Watchdog;
  s_last_reboot_reason_full.code = RebootReasonCode_Watchdog;
  prv_start_recording_after_boot();
  pbl_test_assert(!prv_spool_is_external());
  pbl_test_assert(!fake_ram_in_use());
  // Without the room, a hold the receiver asks for (300 s) does not begin.
  prv_send_receiver_options(0x31, TEST_ALL_RECEIVER_FEATURES, 300);
  pbl_test_assert(!stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
  prv_send_and_confirm_a_slice(0x41);
  pbl_test_assert(!prv_spool_is_external());

  s_uptime_seconds = 60 * 60 - 1;
  prv_send_and_confirm_a_slice(0x42);
  pbl_test_assert(!prv_spool_is_external());
  pbl_test_assert_eq(s_fake_ram_state.power_cycles, 0);

  // An hour up: it moves at the next checkpoint, and the hold begins.
  s_uptime_seconds = 60 * 60;
  prv_send_and_confirm_a_slice(0x43);
  pbl_test_assert(prv_spool_is_external());
  pbl_test_assert(fake_ram_in_use());
  pbl_test_assert(stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
}

PBL_TEST(audio_companion, spool_keeps_to_the_heap_for_a_receiver_that_places_by_arrival) {
  // An app from before STREAM_TIME would file minutes of waiting audio at the wrong time.
  audio_companion_handle_prefs_loaded();
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(!prv_spool_is_external());
  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  pbl_test_assert(!prv_spool_is_external());

  // Saying it understands moves the spool at once, with the frames it has not confirmed yet: while
  // someone talks there are always some.
  prv_send_receiver_options(0x32, TEST_ALL_RECEIVER_FEATURES, 0);
  pbl_test_assert(prv_spool_is_external());
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.frames_queued, TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
  prv_checkpoint_through(0x51, TEST_DRAIN_PUSH_FRAMES - 1);
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.frames_queued, 0);

  // The link dropping does not move it back: this is when the room is needed.
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(prv_spool_is_external());

  // Forgetting the receiver does.
  audio_companion_forget_receiver();
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!prv_spool_is_external());
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion, spool_goes_to_the_external_ram_while_recording) {
  prv_start_recording_after_boot();
  // Empty when the receiver says how it places audio, so it moves before the first frame.
  pbl_test_assert(prv_spool_is_external());
  pbl_test_assert(fake_ram_in_use());
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.capacity_bytes <= AUDIO_COMPANION_EXTRAM_SPOOL_BYTES);
  pbl_test_assert(stats.capacity_bytes >= AUDIO_COMPANION_EXTRAM_SPOOL_BYTES / 2);

  // The recording is what it was: frames in, frames out, in order.
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamData));
  AudioCompanionDiagnostics diag;
  audio_companion_get_diagnostics(&diag);
  pbl_test_assert(diag.spool_external);
  pbl_test_assert_eq(diag.sent_frames, TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(diag.spool_check_failures, 0);
}

PBL_TEST(audio_companion, spool_keeps_to_the_heap_when_the_memory_will_not_power) {
  fake_ram_set_get_result(-5);
  prv_start_recording_after_boot();
  pbl_test_assert(!prv_spool_is_external());
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamData));
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion, what_is_held_goes_out_before_a_low_battery_pause) {
  prv_start_recording_after_boot_for(false);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  s_data_count = 0;
  // A few frames short of a slice are waiting when the battery runs low.
  prv_feed_frames(5);
  pbl_test_assert_eq(s_data_count, 0);
  prv_low_battery(5);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedLowBattery);

  // They are not left for whenever the battery recovers: the next slice takes them out.
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(s_data_count > 0);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.frames_pending_send, 0);

  // And with nothing left the slices stop.
  s_data_count = 0;
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_data_count, 0);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedLowBattery);
}

PBL_TEST(audio_companion, a_pause_flush_the_receiver_refuses_stops_trying) {
  prv_start_recording_after_boot_for(false);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  s_notify_data_succeeds = false; // every send refused from here on
  prv_feed_frames(5);
  prv_low_battery(5);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedLowBattery);

  // It keeps trying for two minutes, then stops waking the watch; the audio waits in the spool.
  s_uptime_seconds += 60;
  prv_send_receiver_health(0x41);
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(audio_companion_test_drain_timer_running());
  s_uptime_seconds += 61;
  prv_send_receiver_health(0x42);
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!audio_companion_test_drain_timer_running());
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.frames_pending_send >= 5);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
}

PBL_TEST(audio_companion, watch_stats_wait_for_a_link_that_can_carry_them) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  s_effective_mtu = sizeof(AudioCompanionWatchStatsMsg) + 2; // one byte short
  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 0);
  s_effective_mtu = sizeof(AudioCompanionWatchStatsMsg) + 3;
  prv_send_receiver_options(0x32, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdWatchStats), 1);
}

PBL_TEST(audio_companion, spool_leaves_the_external_ram_once_a_pause_has_emptied_it) {
  prv_start_recording_after_boot();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES + 5);
  pbl_test_assert(prv_spool_is_external());

  prv_low_battery(5);
  pbl_test_assert(!s_mic_running);
  // Still holding audio the phone has not confirmed: it stays where it is.
  pbl_test_assert(prv_spool_is_external());
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(prv_spool_is_external());

  // Confirmed, the spool is empty and the memory is let go for the length of the pause.
  prv_checkpoint_through(0x51, TEST_DRAIN_PUSH_FRAMES + 4);
  pbl_test_assert(!prv_spool_is_external());
  pbl_test_assert(!fake_ram_in_use());

  // Recording again, it goes back.
  prv_low_battery(80);
  pbl_test_assert(s_mic_running);
  pbl_test_assert(prv_spool_is_external());
}

PBL_TEST(audio_companion, spool_in_the_external_ram_rides_out_a_long_outage) {
  prv_start_recording_after_boot();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_checkpoint_through(0x51, TEST_DRAIN_PUSH_FRAMES - 1);
  // The heap cannot spare a second chunk; in the external RAM that no longer matters.
  audio_companion_spool_test_set_heap_free_bytes(0);

  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  const uint32_t away_frames = 3000; // a minute out of reach
  for (uint32_t i = 0; i < away_frames; i++) {
    prv_feed_frame();
  }
  fake_system_task_callbacks_invoke_pending();
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
  pbl_test_assert_eq(stats.frames_pending_send, away_frames);
  pbl_test_assert(stats.current_bytes >
                  AUDIO_COMPANION_SPOOL_EXTERNAL_CHUNK_BYTES); // several chunks
  pbl_test_assert(s_mic_running);
}

// ---- The capture clock, for audio that waited ----

static uint32_t prv_count_data_msgs(uint8_t msg_id) {
  uint32_t count = 0;
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].length > 0 && s_data_notifications[i].data[0] == msg_id) {
      count++;
    }
  }
  return count;
}

static AudioCompanionStreamTimeMsg prv_last_stream_time(void) {
  const CapturedNotification *found = NULL;
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].length > 0 &&
        s_data_notifications[i].data[0] == AudioCompanionDataMsgIdStreamTime) {
      found = &s_data_notifications[i];
    }
  }
  pbl_test_assert(found);
  pbl_test_assert_eq(found->length, sizeof(AudioCompanionStreamTimeMsg));
  AudioCompanionStreamTimeMsg msg;
  memcpy(&msg, found->data, sizeof(msg));
  return msg;
}

PBL_TEST(audio_companion, stream_time_is_only_for_a_receiver_that_asked) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, 0);
  for (int i = 0; i < 4; i++) {
    s_uptime_seconds += 40;
    prv_send_receiver_health(0x40 + i);
    prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  }
  pbl_test_assert(prv_count_data_msgs(AudioCompanionDataMsgIdStreamData) > 0);
  pbl_test_assert_eq(prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime), 0);
}

PBL_TEST(audio_companion, asking_for_stream_time_gets_the_capture_clock_at_once) {
  s_rtc_time = 1788193700;
  s_rtc_ms = 250;
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime), 0);

  // Seven seconds after the last frame the microphone delivered, on both clocks.
  s_uptime_seconds += 7;
  s_rtc_time += 7;
  prv_send_receiver_health(0x30);
  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_STREAM_TIME, 0);

  pbl_test_assert_eq(prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime), 1);
  const AudioCompanionStreamTimeMsg at = prv_last_stream_time();
  pbl_test_assert_eq(at.stream_id, prv_current_stream_id());
  pbl_test_assert_eq(at.sequence, TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(at.sample_index ==
                  (uint64_t)TEST_DRAIN_PUSH_FRAMES * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES);
  // The wall clock when that sample was captured, not when the message was sent.
  pbl_test_assert(at.wall_ms == (uint64_t)1788193700 * 1000 + 250);
  pbl_test_assert_eq(at.flags, 0);
}

PBL_TEST(audio_companion, stream_time_rides_with_audio_every_thirty_seconds) {
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_send_receiver_options(0x31, AUDIO_COMPANION_RECEIVER_FEATURE_STREAM_TIME, 0);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  const uint32_t after_start = prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime);
  pbl_test_assert(after_start >= 1);

  s_uptime_seconds += 29;
  prv_send_receiver_health(0x32);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime), after_start);

  // Time alone sends nothing; the next audio out carries it, ahead of the frames.
  s_uptime_seconds += 2;
  prv_send_receiver_health(0x33);
  pbl_test_assert_eq(prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime), after_start);
  const uint32_t before = s_data_count;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime), after_start + 1);
  pbl_test_assert_eq(s_data_notifications[before].data[0], AudioCompanionDataMsgIdStreamTime);
  pbl_test_assert_eq(prv_last_stream_time().sequence, 3 * TEST_DRAIN_PUSH_FRAMES);
}

static uint32_t prv_first_data_msg_index(uint8_t msg_id) {
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].length > 0 && s_data_notifications[i].data[0] == msg_id) {
      return i;
    }
  }
  return UINT32_MAX;
}

PBL_TEST(audio_companion, stream_time_places_what_waited_through_an_outage) {
  s_rtc_time = 1788193700;
  s_rtc_ms = 0;
  prv_start_recording_after_boot();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_checkpoint_through(0x51, TEST_DRAIN_PUSH_FRAMES - 1);

  // Out of reach, recording into the spool. Ten minutes later the same app comes back.
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  const uint32_t away_frames = 500;
  for (uint32_t i = 0; i < away_frames; i++) {
    prv_feed_frame();
  }
  fake_system_task_callbacks_invoke_pending();
  s_uptime_seconds += 600;
  s_rtc_time += 600;
  s_data_count = 0;
  prv_subscribe(true, true);
  prv_authenticate();
  // Nothing is assumed about the app that came back until it says so.
  pbl_test_assert_eq(prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime), 0);
  prv_send_receiver_options(0x33, TEST_ALL_RECEIVER_FEATURES, 0);
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();

  // The clock it is given is the one that recorded the audio: ten minutes before it arrives.
  const uint32_t first = prv_first_data_msg_index(AudioCompanionDataMsgIdStreamTime);
  pbl_test_assert(first != UINT32_MAX);
  AudioCompanionStreamTimeMsg at;
  pbl_test_assert_eq(s_data_notifications[first].length, sizeof(at));
  memcpy(&at, s_data_notifications[first].data, sizeof(at));
  pbl_test_assert_eq(at.stream_id, prv_current_stream_id());
  pbl_test_assert(at.sample_index == (uint64_t)(TEST_DRAIN_PUSH_FRAMES + away_frames) *
                                         AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES);
  pbl_test_assert(at.wall_ms == (uint64_t)1788193700 * 1000);
}

PBL_TEST(audio_companion, stream_time_follows_a_stream_start_ahead_of_the_audio) {
  prv_start_recording_after_boot();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  const uint32_t stream_id = prv_current_stream_id();

  // The app goes quiet without a disconnect; the watch keeps recording into the spool.
  s_uptime_seconds += 16;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateAuthorizedIdle);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);

  // It is back, with the session and its options intact.
  s_data_count = 0;
  uint8_t buf[sizeof(AudioCompanionCheckpointMsg)];
  size_t length = 0;
  prv_build_checkpoint(buf, &length, 0x60, stream_id, 0);
  prv_send_control(buf, length);
  prv_feed_frames(1);

  const uint32_t start = prv_first_data_msg_index(AudioCompanionDataMsgIdStreamStart);
  const uint32_t time = prv_first_data_msg_index(AudioCompanionDataMsgIdStreamTime);
  const uint32_t data = prv_first_data_msg_index(AudioCompanionDataMsgIdStreamData);
  pbl_test_assert(start != UINT32_MAX && time != UINT32_MAX && data != UINT32_MAX);
  pbl_test_assert(start < time);
  pbl_test_assert(time < data);
}

// ---- Held delivery ----

#define TEST_HOLD_S (300)

static uint32_t prv_data_frames_sent(void) {
  uint32_t frames = 0;
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].data[0] == AudioCompanionDataMsgIdStreamData) {
      AudioCompanionStreamDataHeader header;
      memcpy(&header, s_data_notifications[i].data, sizeof(header));
      frames += header.frame_count;
    }
  }
  return frames;
}

//! Recording to today's app (the memory trial off), then the app asks to hold. The stream's
//! announcement and the audio already waiting go out first; the hold begins after them.
static uint32_t s_held_stream_id;

static void prv_start_holding(void) {
  prv_start_recording_after_boot();
  pbl_test_assert(prv_spool_is_external());
  prv_send_receiver_options(0x40, TEST_ALL_RECEIVER_FEATURES, TEST_HOLD_S);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  s_held_stream_id = prv_current_stream_id();
  pbl_test_assert(stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
  s_data_count = 0;
}

PBL_TEST(audio_companion, a_hold_sends_nothing_until_it_ends) {
  prv_start_holding();
  pbl_test_assert(stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
  pbl_test_assert_eq(stub_new_timer_timeout(audio_companion_test_get_hold_timer()),
                     TEST_HOLD_S * 1000);

  // A minute of mostly quiet room with a little speech (kept small: the suite captures 64
  // notifications), and a phone saying nothing: nothing goes out, nobody is presumed gone.
  for (int i = 0; i < 60; i++) {
    s_uptime_seconds += 1;
    prv_feed_frames(5);
  }
  pbl_test_assert_eq(s_data_count, 0);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert(!audio_companion_test_drain_timer_running());
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.frames_pending_send, 300);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);

  // The hold ends: the clock reading first, then every held frame, then a hold again.
  s_uptime_seconds += TEST_HOLD_S;
  pbl_test_assert(stub_new_timer_fire(audio_companion_test_get_hold_timer()));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(audio_companion_test_drain_timer_running());
  pbl_test_assert_eq(s_data_notifications[0].data[0], AudioCompanionDataMsgIdStreamTime);
  // The receiver wakes and answers within the window.
  uint8_t buf[sizeof(AudioCompanionCheckpointMsg)];
  size_t length = 0;
  prv_build_checkpoint(buf, &length, 0x41, s_held_stream_id, 0);
  prv_send_control(buf, length);
  prv_run_drain_until_idle();
  pbl_test_assert_eq(prv_data_frames_sent(), 300);
  pbl_test_assert(!audio_companion_test_drain_timer_running());
  pbl_test_assert(stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  AudioCompanionWatchStatsMsg stats_msg = prv_last_watch_stats();
  pbl_test_assert_eq(stats_msg.reason, AudioCompanionWatchStatsReasonBurst);
  pbl_test_assert(stats_msg.flags & AUDIO_COMPANION_WATCH_STATS_FLAG_HOLDING);
  pbl_test_assert_eq(stats_msg.bursts, 1);
  pbl_test_assert(stats_msg.longest_hold_s >= 60);
}

static void prv_fire_catch_up_timer(void) {
  pbl_test_assert(stub_new_timer_fire(audio_companion_test_get_catch_up_timer()));
  fake_system_task_callbacks_invoke_pending();
}

PBL_TEST(audio_companion, a_long_burst_keeps_the_fast_link_until_it_is_out) {
  prv_start_holding();
  prv_feed_frames(400);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
  s_uptime_seconds += TEST_HOLD_S;
  s_notify_data_succeeds = false; // the phone takes nothing for now
  pbl_test_assert(stub_new_timer_fire(audio_companion_test_get_hold_timer()));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);
  pbl_test_assert_eq(s_response_time_period_secs, PBL_BT_RESPONSE_TIME_FOREVER);
  pbl_test_assert_eq(stub_new_timer_timeout(audio_companion_test_get_catch_up_timer()),
                     PBL_BT_MIN_LATENCY_MODE_TIMEOUT_AUDIO_SECS * 1000);

  // It used to be given up after ten seconds, with nearly all of it still to send.
  for (int i = 0; i < 6; i++) {
    s_uptime_seconds += PBL_BT_MIN_LATENCY_MODE_TIMEOUT_AUDIO_SECS;
    prv_send_receiver_health(0x50 + i);
    prv_fire_catch_up_timer();
    pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);
  }

  s_notify_data_succeeds = true;
  s_data_count = 0;
  prv_run_drain_until_idle();
  pbl_test_assert_eq(audio_companion_spool_frames_pending_send(), 0);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
  pbl_test_assert(!stub_new_timer_is_scheduled(audio_companion_test_get_catch_up_timer()));
}

PBL_TEST(audio_companion, falling_ten_seconds_behind_asks_for_the_fast_link) {
  prv_start_recording_after_boot();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);

  // Sent as recorded, and the phone takes less than that.
  s_notify_data_succeeds = false;
  prv_feed_frames(499);
  stub_new_timer_fire(audio_companion_test_get_drain_timer());
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
  prv_feed_frames(1);
  stub_new_timer_fire(audio_companion_test_get_drain_timer());
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);
  prv_fire_catch_up_timer();
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);

  s_notify_data_succeeds = true;
  s_data_count = 0;
  prv_run_drain_until_idle();
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
}

PBL_TEST(audio_companion, a_receiver_gone_in_a_catch_up_gives_the_fast_link_back) {
  prv_start_recording_after_boot();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  s_notify_data_succeeds = false;
  prv_feed_frames(600);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);

  s_uptime_seconds += 16;
  stub_new_timer_fire(audio_companion_test_get_drain_timer());
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateAuthorizedIdle);
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
  pbl_test_assert(!stub_new_timer_is_scheduled(audio_companion_test_get_catch_up_timer()));
}

PBL_TEST(audio_companion, a_burst_the_receiver_never_answers_is_presumed_gone) {
  prv_start_holding();
  prv_feed_frames(500);
  s_uptime_seconds += TEST_HOLD_S;
  pbl_test_assert(stub_new_timer_fire(audio_companion_test_get_hold_timer()));
  fake_system_task_callbacks_invoke_pending();

  // Sixteen seconds of bursting into silence.
  s_uptime_seconds += 16;
  prv_run_drain_until_idle();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  stub_new_timer_fire(audio_companion_test_get_drain_timer());
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateAuthorizedIdle);
  // Still recording into the spool, for when it comes back.
  pbl_test_assert(s_mic_running);
}

PBL_TEST(audio_companion, a_filling_spool_ends_the_hold_early) {
  prv_start_holding();
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  // Half the room, in this suite's small frames.
  uint32_t fed = 0;
  while (s_data_count == 0 && fed < 200000) {
    prv_feed_frames(100);
    fed += 100;
  }
  // The burst began: its clock reading is out and the drain is sending the rest.
  pbl_test_assert_eq(prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime), 1);
  pbl_test_assert(audio_companion_test_drain_timer_running());
  pbl_test_assert(!stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.high_water_bytes * 100 >= stats.capacity_bytes * 50);
  pbl_test_assert(stats.high_water_bytes * 100 <
                  stats.capacity_bytes * 60); // early, not at the edge
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
}

PBL_TEST(audio_companion, asking_to_stop_holding_sends_what_was_held_at_once) {
  prv_start_holding();
  prv_feed_frames(300);
  pbl_test_assert_eq(s_data_count, 0);
  prv_send_receiver_options(0x41, TEST_ALL_RECEIVER_FEATURES, 0);
  pbl_test_assert(!stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
  prv_run_drain_until_idle();
  pbl_test_assert_eq(prv_data_frames_sent(), 300);
  // And live again after that.
  s_data_count = 0;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(prv_data_frames_sent() > 0);
}

PBL_TEST(audio_companion, no_hold_without_the_room_for_it) {
  // The memory will not power: the spool is on the heap and holds seconds, so the request is
  // ignored.
  fake_ram_set_get_result(-5);
  prv_start_recording_after_boot();
  pbl_test_assert(!prv_spool_is_external());
  prv_send_receiver_options(0x40, TEST_ALL_RECEIVER_FEATURES, TEST_HOLD_S);
  pbl_test_assert(!stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
  s_data_count = 0;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(prv_data_frames_sent() > 0);
}

PBL_TEST(audio_companion, no_hold_for_a_receiver_that_places_by_arrival) {
  prv_start_recording_after_boot();
  prv_send_receiver_options(0x40, AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS, TEST_HOLD_S);
  pbl_test_assert(!stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
}

PBL_TEST(audio_companion, switching_recording_off_sends_what_was_held_first) {
  prv_start_holding();
  prv_feed_frames(300);
  pbl_test_assert_eq(s_data_count, 0);
  audio_companion_set_enabled(false);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateDisabled);
  prv_run_drain_until_idle();
  pbl_test_assert_eq(prv_data_frames_sent(), 300);
  // Then the stream ends, after its audio.
  const CapturedNotification *stop = prv_find_data_msg(AudioCompanionDataMsgIdStreamStop);
  pbl_test_assert(stop);
  pbl_test_assert(stop > prv_find_data_msg(AudioCompanionDataMsgIdStreamData));
  pbl_test_assert(!prv_spool_is_external());
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion, what_cannot_be_sent_at_a_stop_is_reported_lost) {
  prv_start_holding();
  prv_feed_frames(300);
  s_notify_data_succeeds = false; // the link refuses everything from here on
  audio_companion_set_enabled(false);
  s_uptime_seconds += 121;
  prv_send_receiver_health(0x42);
  s_notify_data_succeeds = true;
  prv_run_drain_until_idle();
  // The flush gave up; the stream ended with its unsent audio reported as loss, not dropped.
  const CapturedNotification *gap = prv_find_data_msg(AudioCompanionDataMsgIdStreamGap);
  pbl_test_assert(gap);
  AudioCompanionStreamGapMsg gap_msg;
  memcpy(&gap_msg, gap->data, sizeof(gap_msg));
  pbl_test_assert_eq(gap_msg.reason, AudioCompanionGapReasonSpoolOverflow);
  pbl_test_assert_eq(gap_msg.missing_frame_count, 300);
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamStop));
}

//! No unsent frame was dropped or called lost. The few sent but never confirmed go out again.
static void prv_assert_the_rest_was_sent(uint32_t frames) {
  pbl_test_assert_eq(prv_data_frames_sent(), frames + TEST_DRAIN_PUSH_FRAMES);
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].data[0] == AudioCompanionDataMsgIdStreamGap) {
      AudioCompanionStreamGapMsg gap;
      memcpy(&gap, s_data_notifications[i].data, sizeof(gap));
      pbl_test_assert(gap.reason != AudioCompanionGapReasonSpoolOverflow);
    }
  }
}

//! Recording is stopped with 300 frames held, and the receiver leaves before they are out. It
//! returns still wanting no recording and says so again: the frames, then the end of the stream.
static void prv_assert_a_stop_survives(void (*receiver_leaves)(void)) {
  prv_start_holding();
  prv_feed_frames(300);
  uint8_t pause[sizeof(AudioCompanionPauseRequestMsg)];
  size_t length = 0;
  prv_build_pause(pause, &length, 0x43, AudioCompanionPauseReasonUser);
  s_notify_data_succeeds = false;
  prv_send_control(pause, length);
  pbl_test_assert(!s_mic_running);
  receiver_leaves();
  fake_system_task_callbacks_invoke_pending();
  s_notify_data_succeeds = true;
  s_data_count = 0;
  prv_subscribe(true, true);
  prv_authenticate();
  prv_send_control(pause, length);
  prv_run_drain_until_idle();
  pbl_test_assert(!s_mic_running);
  prv_assert_the_rest_was_sent(300);
  const CapturedNotification *stop = prv_find_data_msg(AudioCompanionDataMsgIdStreamStop);
  pbl_test_assert(stop);
  pbl_test_assert(stop > prv_find_data_msg(AudioCompanionDataMsgIdStreamData));
  pbl_test_assert(!prv_spool_is_external());
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion, a_stop_survives_the_link_going_down) {
  prv_assert_a_stop_survives(audio_companion_handle_disconnect);
}

static void prv_receiver_app_closes(void) {
  prv_subscribe(false, false); // its subscriptions go; the phone keeps the link for other apps
}

PBL_TEST(audio_companion, a_stop_survives_the_app_closing_on_a_link_that_stays) {
  prv_assert_a_stop_survives(prv_receiver_app_closes);
}

static void prv_receiver_goes_silent(void) {
  s_uptime_seconds += 60;
  stub_new_timer_fire(audio_companion_test_get_drain_timer());
}

PBL_TEST(audio_companion, a_stop_survives_a_receiver_presumed_gone) {
  prv_assert_a_stop_survives(prv_receiver_goes_silent);
}

PBL_TEST(audio_companion, audio_waiting_when_recording_is_switched_off_goes_out_once_it_is_on) {
  prv_start_holding();
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  prv_feed_frames(300);
  audio_companion_set_enabled(false);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!s_mic_running);
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_run_drain_until_idle();
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(prv_current_stream_id(), s_held_stream_id);
  prv_assert_the_rest_was_sent(300);
}

PBL_TEST(audio_companion, a_long_backlog_is_all_sent_before_a_stop_ends_the_stream) {
  prv_start_holding();
  prv_feed_frames(1500);
  audio_companion_set_enabled(false);
  // Slow, but every slice gets something through: the receiver is taking it.
  uint32_t frames = 0;
  uint32_t seconds = 0;
  bool stopped = false;
  for (int slice = 0; slice < 200 && !stopped; slice++) {
    s_data_count = 0;
    s_uptime_seconds += 60;
    seconds += 60;
    prv_send_receiver_health(0x42);
    if (!stub_new_timer_fire(audio_companion_test_get_drain_timer())) {
      break;
    }
    if (slice == 0) {
      // No frames arrive to ask for slices, so the timer alone has to keep ahead of real time.
      pbl_test_assert(stub_new_timer_timeout(audio_companion_test_get_drain_timer()) <= 100);
    }
    fake_system_task_callbacks_invoke_pending();
    frames += prv_data_frames_sent();
    pbl_test_assert(!prv_find_data_msg(AudioCompanionDataMsgIdStreamGap));
    stopped = prv_find_data_msg(AudioCompanionDataMsgIdStreamStop) != NULL;
  }
  pbl_test_assert(seconds > 240); // well past what one refused flush is given
  pbl_test_assert_eq(frames, 1500);
  pbl_test_assert(stopped);
}

PBL_TEST(audio_companion, a_quiet_hold_still_checks_in) {
  // Nothing worth sending all hold long: the burst is a question and the clock reading.
  prv_start_holding();
  const uint32_t probes_before = prv_count_control_msgs(AudioCompanionCtrlMsgIdStateChanged);
  s_uptime_seconds += TEST_HOLD_S;
  pbl_test_assert(stub_new_timer_fire(audio_companion_test_get_hold_timer()));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_count_data_msgs(AudioCompanionDataMsgIdStreamTime), 1);
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdStateChanged),
                     probes_before + 1);

  // It does not hold again until the receiver has answered.
  stub_new_timer_fire(audio_companion_test_get_drain_timer());
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
  prv_send_receiver_health(0x43);
  prv_run_drain_until_idle();
  pbl_test_assert(stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

PBL_TEST(audio_companion, a_quiet_burst_nobody_answers_is_presumed_gone) {
  prv_start_holding();
  s_uptime_seconds += TEST_HOLD_S;
  pbl_test_assert(stub_new_timer_fire(audio_companion_test_get_hold_timer()));
  fake_system_task_callbacks_invoke_pending();
  s_uptime_seconds += 16;
  prv_run_drain_until_idle();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateAuthorizedIdle);
  pbl_test_assert(s_mic_running);
  pbl_test_assert(!audio_companion_test_drain_timer_running());
}

PBL_TEST(audio_companion, checkpoints_during_a_stop_do_not_undo_it) {
  prv_start_holding();
  prv_feed_frames(200);
  uint8_t buf[sizeof(AudioCompanionPauseRequestMsg)];
  size_t length = 0;
  prv_build_pause(buf, &length, 0x44, AudioCompanionPauseReasonUser);
  prv_send_control(buf, length);
  pbl_test_assert(!s_mic_running);

  // The receiver stores the flushed audio and checkpoints it, with no pause flag of its own.
  stub_new_timer_fire(audio_companion_test_get_drain_timer());
  fake_system_task_callbacks_invoke_pending();
  uint8_t cp[sizeof(AudioCompanionCheckpointMsg)];
  size_t cp_length = 0;
  prv_build_checkpoint(cp, &cp_length, 0x45, s_held_stream_id, 30);
  prv_send_control(cp, cp_length);
  pbl_test_assert(!s_mic_running);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPolicy);

  prv_run_drain_until_idle();
  pbl_test_assert(prv_find_data_msg(AudioCompanionDataMsgIdStreamStop));
  pbl_test_assert(!s_mic_running);
}

PBL_TEST(audio_companion, recording_again_before_a_stop_finishes_keeps_the_time_off_as_a_gap) {
  prv_start_holding();
  prv_feed_frames(200);
  audio_companion_set_enabled(false);
  pbl_test_assert(!s_mic_running);

  // Back on a few seconds later, before the held audio is out: the same stream carries on.
  s_uptime_seconds += 5;
  prv_send_receiver_health(0x46);
  audio_companion_set_enabled(true);
  pbl_test_assert(s_mic_running);
  pbl_test_assert(!prv_find_data_msg(AudioCompanionDataMsgIdStreamStop));
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  bool found = false;
  for (uint32_t i = 0; i < s_data_count; i++) {
    if (s_data_notifications[i].data[0] != AudioCompanionDataMsgIdStreamGap) {
      continue;
    }
    AudioCompanionStreamGapMsg gap;
    memcpy(&gap, s_data_notifications[i].data, sizeof(gap));
    if (gap.reason == AudioCompanionGapReasonUserDisabled) {
      found = true;
      pbl_test_assert(gap.missing_frame_count >= 5 * 50 - 50);
    }
  }
  pbl_test_assert(found);
}

PBL_TEST(audio_companion, a_firmware_update_sends_what_is_held_first) {
  prv_start_holding();
  prv_feed_frames(200);
  pbl_test_assert_eq(s_data_count, 0);
  audio_companion_set_runlevel(RunLevel_FirmwareUpdate);
  pbl_test_assert(!s_mic_running);
  prv_run_drain_until_idle();
  pbl_test_assert_eq(prv_data_frames_sent(), 200);
}

static AudioCompanionSpoolStats prv_spool_stats(void) {
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  return stats;
}

//! With the spool in the external RAM, only its room ends a recording the phone is away from: not
//! the time, and before anything it holds is lost.
PBL_TEST(audio_companion, external_spool_keeps_capturing_until_only_its_reserve_is_left) {
  prv_start_recording_after_boot();
  pbl_test_assert(prv_spool_is_external());
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  s_encoded_length = 100;

  // The receiver goes quiet past the liveness window, and stays away for most of a day.
  s_uptime_seconds += 16;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateAuthorizedIdle);
  s_uptime_seconds += 20 * 60 * 60;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert(s_mic_running);

  for (int i = 0; i < 1000 && s_mic_running; i++) {
    prv_feed_frames(10);
  }
  pbl_test_assert(!s_mic_running);
  AudioCompanionSpoolStats stats = prv_spool_stats();
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
  const uint32_t free_bytes = stats.capacity_bytes - stats.current_bytes;
  pbl_test_assert(free_bytes > 0);
  pbl_test_assert(free_bytes <= 2 * AUDIO_COMPANION_SPOOL_EXTERNAL_CHUNK_BYTES);

  // The phone is back: recording starts again in the reserve, over nothing that waits.
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert(s_mic_running);
  s_data_count = 0;
  prv_feed_frames(100);
  for (int i = 0; i < 10000 && prv_spool_stats().frames_pending_send > 0; i++) {
    s_data_count = 0;
    stub_new_timer_fire(audio_companion_test_get_drain_timer());
    fake_system_task_callbacks_invoke_pending();
  }
  pbl_test_assert_eq(prv_spool_stats().dropped_overflow_frames, 0);
  pbl_test_assert_eq(prv_spool_stats().frames_pending_send, 0);
}

// ---- Both microphones, all the time ----

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
#define TEST_BOTH_MICS_FEATURES \
  (TEST_ALL_RECEIVER_FEATURES | AUDIO_COMPANION_RECEIVER_FEATURE_SECOND_MIC)
#define TEST_FIRST_MIC  (700)
#define TEST_SECOND_MIC (-300)

static void prv_feed_both_mics(uint32_t frames) {
  for (uint32_t i = 0; i < frames; i++) {
    pbl_test_assert(s_mic_running);
    pbl_test_assert_eq(s_mic_channels, 2);
    pbl_test_assert_eq(s_dual_mic_buffer_len, 2 * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES);
    for (size_t j = 0; j < s_dual_mic_buffer_len; j++) {
      s_dual_mic_buffer[j] = (j & 1) ? TEST_SECOND_MIC : TEST_FIRST_MIC;
    }
    s_mic_handler(s_dual_mic_buffer, s_dual_mic_buffer_len, s_mic_context);
  }
  fake_system_task_callbacks_invoke_pending();
}

//! Recording to an app that asks for both microphones, after the restart that asking causes.
static void prv_start_recording_both_mics(void) {
  prv_start_recording_after_boot();
  pbl_test_assert_eq(s_mic_channels, 1);
  prv_send_receiver_options(0x41, TEST_BOTH_MICS_FEATURES, 0);
  pbl_test_assert_eq(s_mic_channels, 2);
  pbl_test_assert(prv_spool_is_external());
}

//! The size every frame of the captured STREAM_DATA has, or -1 when they differ or there are none.
static int prv_sent_frame_size(void) {
  int size = -1;
  for (uint32_t i = 0; i < s_data_count; i++) {
    const uint8_t *data = s_data_notifications[i].data;
    if (data[0] != AudioCompanionDataMsgIdStreamData) {
      continue;
    }
    AudioCompanionStreamDataHeader header;
    memcpy(&header, data, sizeof(header));
    size_t at = sizeof(header);
    for (uint8_t f = 0; f < header.frame_count; f++) {
      uint16_t length;
      memcpy(&length, data + at, sizeof(length));
      if (size >= 0 && size != length) {
        return -1;
      }
      size = length;
      at += sizeof(length) + length;
    }
    pbl_test_assert_eq(at, s_data_notifications[i].length);
  }
  return size;
}

PBL_TEST(audio_companion, both_mics_are_recorded_only_for_a_receiver_that_asks) {
  uint8_t buf[AUDIO_COMPANION_INFO_SIZE];
  size_t length = sizeof(buf);
  audio_companion_fill_info(buf, &length);
  AudioCompanionInfo info;
  memcpy(&info, buf, sizeof(info));
  pbl_test_assert(info.watch_capabilities & AUDIO_COMPANION_CAPABILITY_SECOND_MIC);

  prv_start_recording_after_boot();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(s_mic_channels, 1);
  pbl_test_assert(!s_second_encoder_exists);
  pbl_test_assert_eq(prv_sent_frame_size(), s_encoded_length);
}

PBL_TEST(audio_companion, both_mics_travel_in_one_frame) {
  prv_start_recording_after_boot();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  s_uptime_seconds += 1;
  s_data_count = 0;
  prv_send_receiver_options(0x41, TEST_BOTH_MICS_FEATURES, 0);
  pbl_test_assert_eq(s_mic_starts, 2);
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);

  // The first encoder heard the first microphone and the second the other
  pbl_test_assert_eq(s_first_mic_sample, TEST_FIRST_MIC);
  pbl_test_assert_eq(s_second_mic_sample, TEST_SECOND_MIC);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  struct audio_companion_work w;
  audio_companion_take_work(&w);
  pbl_test_assert_eq(w.first_calls, 2 * TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(w.second_calls, TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(w.secondary, (uint64_t)w.second_calls * 20000000U);
#endif
  pbl_test_assert_eq(s_second_encoded_frames, TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_sent_frame_size(), 2 * s_encoded_length);
  const CapturedNotification *data = prv_find_data_msg(AudioCompanionDataMsgIdStreamData);
  const uint8_t *frame = data->data + sizeof(AudioCompanionStreamDataHeader) + sizeof(uint16_t);
  pbl_test_assert_eq(frame[0], 0x53);
  pbl_test_assert_eq(frame[s_encoded_length], 0x2a);

  // The restart is an honest gap in one recording, as long as it took, and the count carries on
  AudioCompanionStreamGapMsg gap;
  pbl_test_assert(prv_last_gap_with_reason(AudioCompanionGapReasonMicConflict, &gap));
  pbl_test_assert_eq(gap.first_missing_sequence, TEST_DRAIN_PUSH_FRAMES);
  AudioCompanionStreamDataHeader header;
  memcpy(&header, data->data, sizeof(header));
  pbl_test_assert_eq(header.first_sequence, TEST_DRAIN_PUSH_FRAMES + gap.missing_frame_count);
  pbl_test_assert(!prv_find_data_msg(AudioCompanionDataMsgIdStreamStart));

  prv_send_receiver_options(0x42, TEST_BOTH_MICS_FEATURES, 0);
  pbl_test_assert(prv_last_watch_stats().flags & AUDIO_COMPANION_WATCH_STATS_FLAG_SECOND_MIC);
  pbl_test_assert_eq(s_mic_starts, 2); // asked again, nothing to change
}

PBL_TEST(audio_companion, both_mics_start_in_the_middle_of_talk) {
  // Some frames are always on their way to be confirmed, so the spool is never empty. It takes the
  // second microphone's all the same.
  audio_companion_handle_prefs_loaded();
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_feed_frames(3); // too few to send yet
  s_data_count = 0;
  prv_send_receiver_options(0x41, TEST_BOTH_MICS_FEATURES, 0);
  pbl_test_assert(prv_spool_is_external());
  pbl_test_assert_eq(s_mic_channels, 2);
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(s_second_encoded_frames, TEST_DRAIN_PUSH_FRAMES);

  // Those it held come first, each once.
  const CapturedNotification *data = prv_find_data_msg(AudioCompanionDataMsgIdStreamData);
  pbl_test_assert(data != NULL);
  AudioCompanionStreamDataHeader header;
  memcpy(&header, data->data, sizeof(header));
  pbl_test_assert_eq(header.first_sequence, TEST_DRAIN_PUSH_FRAMES);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.frames_queued, 2 * TEST_DRAIN_PUSH_FRAMES + 3);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
}

PBL_TEST(audio_companion, both_mics_carry_on_while_the_phone_is_away) {
  prv_start_recording_both_mics();
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  const int starts = s_mic_starts;
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  const uint32_t second_frames = s_second_encoded_frames;
  prv_feed_both_mics(100);
  pbl_test_assert_eq(s_second_encoded_frames, second_frames + 100);

  // Back, and the microphone never stopped for it
  prv_subscribe(true, true);
  prv_authenticate();
  prv_send_receiver_options(0x43, TEST_BOTH_MICS_FEATURES, 0);
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(s_mic_starts, starts);

  // An older app takes over: one microphone again
  prv_send_receiver_options(0x44, TEST_ALL_RECEIVER_FEATURES, 0);
  pbl_test_assert_eq(s_mic_channels, 1);
  pbl_test_assert(!s_second_encoder_exists);
  prv_run_drain_until_idle();
  s_data_count = 0;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_sent_frame_size(), s_encoded_length);
}

PBL_TEST(audio_companion, second_mic_gives_way_to_a_busy_watch) {
  prv_start_recording_both_mics();
  prv_feed_both_mics(1);
  s_mic_behind = true;
  prv_feed_both_mics(5);
  pbl_test_assert_eq(s_second_encoded_frames, 1);
  s_mic_behind = false;
  s_second_missing = true; // silence in its place is not a recording of it
  prv_feed_both_mics(5);
  pbl_test_assert_eq(s_second_encoded_frames, 1);
  s_second_missing = false;
  prv_feed_both_mics(1);
  pbl_test_assert_eq(s_second_encoded_frames, 2);
  pbl_test_assert_eq(s_encoded_frames, 12);
}

PBL_TEST(audio_companion, second_mic_makes_way_for_the_first_only_when_room_runs_out) {
  prv_start_recording_both_mics();
  prv_run_drain_until_idle();
  s_encoded_length = 42;
  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  const uint32_t reserve = 2 * AUDIO_COMPANION_SPOOL_EXTERNAL_CHUNK_BYTES;

  // Both, whole, for as long as there is room.
  uint32_t fed = 0;
  while (prv_spool_stats().capacity_bytes - prv_spool_stats().current_bytes >= reserve) {
    prv_feed_both_mics(1);
    fed++;
  }
  pbl_test_assert_eq(s_second_encoded_frames, fed);
  pbl_test_assert_eq(
      audio_companion_spool_second_chunks(),
      prv_spool_stats().current_bytes / AUDIO_COMPANION_SPOOL_EXTERNAL_CHUNK_BYTES - 1);

  // Then the oldest of the second goes, a chunk or so at a time, and both go on being recorded.
  const uint32_t both_chunks = audio_companion_spool_second_chunks();
  prv_feed_both_mics(100);
  fed += 100;
  pbl_test_assert_eq(s_second_encoded_frames, fed);
  pbl_test_assert(audio_companion_spool_second_chunks() < both_chunks);
  pbl_test_assert(audio_companion_spool_second_chunks() >= both_chunks - 3);
  pbl_test_assert(prv_spool_stats().capacity_bytes - prv_spool_stats().current_bytes >= reserve);

  // Recording ends when the first has all the room but the reserve, and it has lost nothing.
  for (int i = 0; i < 10000 && s_mic_running; i++) {
    prv_feed_both_mics(1);
    fed++;
  }
  pbl_test_assert(!s_mic_running);
  AudioCompanionSpoolStats stats = prv_spool_stats();
  pbl_test_assert_eq(audio_companion_spool_second_chunks(), 0);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
  pbl_test_assert_eq(stats.frames_queued, fed);
  pbl_test_assert(stats.capacity_bytes > stats.current_bytes);
  // Nothing but the first's frames is left, to within the ends of two chunks.
  pbl_test_assert(fed * (AUDIO_COMPANION_SPOOL_RECORD_HEADER_BYTES + s_encoded_length) >
                  stats.current_bytes - 2 * AUDIO_COMPANION_SPOOL_EXTERNAL_CHUNK_BYTES);
}

PBL_TEST(audio_companion, second_mic_stays_out_of_a_spool_on_the_heap) {
  s_last_reboot_reason = RebootReasonCode_Watchdog;
  s_last_reboot_reason_full.code = RebootReasonCode_Watchdog;
  audio_companion_test_reset();
  mic_manager_init();
  audio_companion_init();
  prv_start_recording_after_boot();
  prv_send_receiver_options(0x41, TEST_BOTH_MICS_FEATURES, 0);
  pbl_test_assert(!prv_spool_is_external());
  // Its frames would be thrown away there, so it takes no memory from the first one's room either
  pbl_test_assert_eq(s_mic_channels, 1);
  pbl_test_assert(!s_second_encoder_exists);
  pbl_test_assert_eq(s_mic_starts, 1);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(prv_sent_frame_size(), s_encoded_length);

  // An hour after the fault the spool moves, and the second microphone comes with it
  s_uptime_seconds = 60 * 60;
  prv_send_receiver_health(0x42);
  prv_checkpoint_through(0x43, 0);
  pbl_test_assert(prv_spool_is_external());
  prv_feed_frames(50);
  pbl_test_assert_eq(s_mic_channels, 2);
}

PBL_TEST(audio_companion, a_refusal_of_the_external_ram_does_not_last_the_whole_stream) {
  fake_ram_set_get_result(-5);
  prv_start_recording_after_boot();
  prv_send_receiver_options(0x41, TEST_BOTH_MICS_FEATURES, 0);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  fake_ram_set_get_result(0);
  prv_checkpoint_through(0x42, 0);
  pbl_test_assert(!prv_spool_is_external()); // not at every checkpoint
  pbl_test_assert_eq(s_mic_channels, 1);

  s_uptime_seconds += 5 * 60;
  prv_send_receiver_health(0x43);
  prv_checkpoint_through(0x44, 1);
  pbl_test_assert(prv_spool_is_external());
  prv_feed_frames(50);
  pbl_test_assert_eq(s_mic_channels, 2);
}

PBL_TEST(audio_companion, the_next_app_does_not_inherit_what_a_revoked_one_asked_for) {
  prv_start_recording_both_mics();
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  AudioCompanionAuthRevokeMsg revoke = {.msg_id = AudioCompanionCtrlMsgIdAuthRevoke};
  for (uint8_t i = 0; i < AUDIO_COMPANION_RECEIVER_ID_BYTES; i++) {
    revoke.receiver_id[i] = i;
  }
  prv_send_control((const uint8_t *)&revoke, sizeof(revoke));
  pbl_test_assert(!s_mic_running);
  pbl_test_assert(!prv_spool_is_external());

  // One from before both existed: it never sends its options
  prv_authenticate();
  audio_companion_handle_consent_response(true);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
  pbl_test_assert_eq(s_mic_channels, 1);
  pbl_test_assert(!prv_spool_is_external());
}

PBL_TEST(audio_companion, one_mic_records_when_both_cannot) {
  for (int cause = 0; cause < 2; cause++) {
    s_second_encoder_fits = cause != 0;
    s_mic_both_start_succeeds = cause != 1;
    prv_start_recording_after_boot();
    prv_send_receiver_options(0x41, TEST_BOTH_MICS_FEATURES, 0);
    pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
    pbl_test_assert_eq(s_mic_channels, 1);
    pbl_test_assert(!s_second_encoder_exists);
    const int starts = s_mic_starts;
    prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
    prv_send_receiver_options(0x42, TEST_BOTH_MICS_FEATURES, 0);
    pbl_test_assert_eq(s_mic_starts, starts); // not tried over and over

    // The next time the microphone starts, both are tried again
    s_second_encoder_fits = true;
    s_mic_both_start_succeeds = true;
    audio_companion_set_enabled(false);
    fake_system_task_callbacks_invoke_pending();
    pbl_test_assert(!s_mic_running);
    audio_companion_set_enabled(true);
    fake_system_task_callbacks_invoke_pending();
    pbl_test_assert_eq(s_mic_channels, 2);
    audio_companion_set_enabled(false);
    fake_system_task_callbacks_invoke_pending();
    pbl_test_assert(!s_second_encoder_exists);
    audio_companion_handle_disconnect();
    fake_system_task_callbacks_invoke_pending();
  }
}

PBL_TEST(audio_companion, second_mic_gives_its_memory_back_without_a_break) {
  prv_start_recording_both_mics();
  prv_feed_both_mics(50);
  const int starts = s_mic_starts;
  const uint32_t before = s_second_encoded_frames;
  pbl_test_assert_eq(before, 50);

  audio_companion_spool_test_set_heap_free_bytes(15 * 1024);
  prv_feed_both_mics(100);
  pbl_test_assert(!s_second_encoder_exists);
  pbl_test_assert(s_second_encoded_frames < before + 50);
  audio_companion_spool_test_set_heap_free_bytes(24 * 1024); // more, but not enough yet
  const uint32_t without = s_second_encoded_frames;
  prv_feed_both_mics(100);
  pbl_test_assert_eq(s_second_encoded_frames, without);
  audio_companion_spool_test_set_heap_free_bytes(27 * 1024); // what a Round 2 gets back to
  prv_feed_both_mics(100);
  pbl_test_assert(s_second_encoded_frames > without);

  // The first microphone was recorded throughout, by a microphone that never stopped
  pbl_test_assert_eq(s_encoded_frames, 350);
  pbl_test_assert_eq(s_mic_starts, starts);
}

PBL_TEST(audio_companion, both_mics_are_tried_again_in_a_quiet_moment_with_memory) {
  audio_companion_spool_test_set_heap_free_bytes(40 * 1024);
  prv_start_recording_after_boot();
  audio_companion_set_silence_mode(AudioCompanionSilenceModeLight);
  prv_send_receiver_options(0x41, TEST_BOTH_MICS_FEATURES, 0);
  pbl_test_assert_eq(s_mic_channels, 1);
  const int starts = s_mic_starts;
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, TEST_LIGHT_WINDOW_FRAMES + 100);
  pbl_test_assert_eq(s_mic_starts, starts); // not at once
  s_data_count = 0;
  s_uptime_seconds += 601;
  audio_companion_spool_test_set_heap_free_bytes(30 * 1024);
  prv_feed_frames_at_level(TEST_QUIET_LEVEL, 100);
  pbl_test_assert_eq(s_mic_starts, starts);
  audio_companion_spool_test_set_heap_free_bytes(60 * 1024);
  s_data_count = 0;
  prv_feed_frames_at_level(900, 200); // someone is talking
  pbl_test_assert_eq(s_mic_starts, starts);
  for (uint32_t i = 0; i < 2 * TEST_LIGHT_WINDOW_FRAMES && s_mic_channels == 1; i++) {
    s_data_count = 0;
    prv_feed_frames_at_level(TEST_QUIET_LEVEL, 1);
  }
  pbl_test_assert_eq(s_mic_channels, 2);
  pbl_test_assert_eq(s_mic_starts, starts + 1);
  s_data_count = 0;
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
}

PBL_TEST(audio_companion, both_mics_are_tried_again_where_it_is_never_quiet) {
  audio_companion_spool_test_set_heap_free_bytes(40 * 1024);
  prv_start_recording_after_boot();
  prv_send_receiver_options(0x41, TEST_BOTH_MICS_FEATURES, 0);
  pbl_test_assert_eq(s_mic_channels, 1);
  audio_companion_spool_test_set_heap_free_bytes(60 * 1024);
  s_uptime_seconds += 29 * 60;
  s_data_count = 0;
  prv_send_receiver_health(0x42);
  prv_feed_frames(100);
  pbl_test_assert_eq(s_mic_channels, 1);
  s_uptime_seconds += 60;
  s_data_count = 0;
  prv_send_receiver_health(0x43);
  prv_feed_frames(50);
  pbl_test_assert_eq(s_mic_channels, 2);
}

//! A frame that was already on its way when the microphone was told to stop.
static void prv_last_frame_before_the_stop(void) {
  s_on_mic_stop = NULL;
  prv_feed_frame_at_level(900);
}

PBL_TEST(audio_companion, the_break_for_the_second_mic_is_counted_whole) {
  prv_start_recording_after_boot();
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  s_data_count = 0;
  s_on_mic_stop = prv_last_frame_before_the_stop;
  prv_send_receiver_options(0x41, TEST_BOTH_MICS_FEATURES, 0);
  pbl_test_assert(!s_on_mic_stop);
  pbl_test_assert_eq(s_mic_channels, 2);
  s_uptime_seconds += 2;
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  uint32_t gaps = 0;
  for (uint32_t i = 0; i < s_data_count; i++) {
    AudioCompanionStreamGapMsg gap;
    if (s_data_notifications[i].data[0] == AudioCompanionDataMsgIdStreamGap) {
      memcpy(&gap, s_data_notifications[i].data, sizeof(gap));
      pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonMicConflict);
      pbl_test_assert_eq(gap.missing_frame_count, 99); // 2 s, less the frame that ends them
      gaps++;
    }
  }
  pbl_test_assert_eq(gaps, 1);
}

PBL_TEST(audio_companion, both_mics_come_back_after_dictation) {
  prv_start_recording_both_mics();
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  static int16_t s_dictation_frame[AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES];
  pbl_test_assert(mic_manager_acquire(MicClientVoiceDictation, prv_other_mic_handler, NULL,
                                      s_dictation_frame, AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES,
                                      NULL, NULL));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(s_mic_channels, 1);
  pbl_test_assert(!s_second_encoder_exists); // its memory is dictation's to use
  mic_manager_release(MicClientVoiceDictation);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
  pbl_test_assert_eq(s_mic_channels, 2);
  s_uptime_seconds += 1;
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(s_second_encoded_frames, 2 * TEST_DRAIN_PUSH_FRAMES);
}

PBL_TEST(audio_companion, a_burst_in_quiet_still_goes_out_quickly) {
  prv_start_recording_both_mics();
  s_encoded_length = 42;
  prv_send_receiver_options(0x40, TEST_BOTH_MICS_FEATURES, TEST_HOLD_S);
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  s_data_count = 0;
  prv_feed_both_mics(400);
  TimerID drain = audio_companion_test_get_drain_timer();
  pbl_test_assert(!audio_companion_test_drain_timer_running());

  // The hold ends in a quiet room, so no frames come to ask for slices: the timer sends it all
  pbl_test_assert(stub_new_timer_fire(audio_companion_test_get_hold_timer()));
  fake_system_task_callbacks_invoke_pending();
  prv_send_receiver_health(0x45);
  pbl_test_assert(stub_new_timer_fire(drain));
  pbl_test_assert_eq(stub_new_timer_timeout(drain), 100);
  fake_system_task_callbacks_invoke_pending();
  uint32_t slices = 0;
  while (audio_companion_test_drain_timer_running()) {
    s_data_count = 0;
    pbl_test_assert(stub_new_timer_fire(drain));
    fake_system_task_callbacks_invoke_pending();
    pbl_test_assert(++slices < 40);
  }
  // What is left is less than a slice, and the next burst takes it
  pbl_test_assert(audio_companion_spool_frames_pending_send() < TEST_DRAIN_PUSH_FRAMES);
}

//! Recording from both microphones as it passes on a watch: a frame every 20 ms, and the drain timer
//! when it is due, which every slice the frames ask for puts off. Returns how many frames went by
//! before the hold began again.
static uint32_t prv_frames_until_held_again(uint32_t most) {
  TimerID drain = audio_companion_test_get_drain_timer();
  uint32_t due_ms = stub_new_timer_timeout(drain);
  for (uint32_t frame = 1; frame <= most; frame++) {
    s_data_count = 0; // the suite captures 64 notifications
    prv_feed_both_mics(1);
    if (!audio_companion_test_drain_timer_running()) {
      return frame;
    }
    if (s_data_count > 0) {
      due_ms = stub_new_timer_timeout(drain);
    } else if (due_ms > AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS) {
      due_ms -= AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS;
    } else {
      stub_new_timer_fire(drain);
      fake_system_task_callbacks_invoke_pending();
      if (!audio_companion_test_drain_timer_running()) {
        return frame;
      }
      due_ms = stub_new_timer_timeout(drain);
    }
  }
  return most;
}

PBL_TEST(audio_companion, a_burst_of_both_mics_ends_while_they_record) {
  prv_start_recording_both_mics();
  s_encoded_length = 42; // two frames of both to a notification, as on the watch
  s_effective_mtu = 247;
  prv_send_receiver_options(0x40, TEST_BOTH_MICS_FEATURES, TEST_HOLD_S);
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  prv_run_drain_until_idle();
  s_data_count = 0;
  pbl_test_assert(!audio_companion_test_drain_timer_running());

  for (int burst = 0; burst < 2; burst++) {
    prv_feed_both_mics(200); // little enough that this suite's small spool never sends early
    s_uptime_seconds += TEST_HOLD_S;
    pbl_test_assert(stub_new_timer_fire(audio_companion_test_get_hold_timer()));
    fake_system_task_callbacks_invoke_pending();
    prv_send_receiver_health(0x45 + burst);
    // What was held goes out in seconds, and what is recorded meanwhile does not keep it going.
    pbl_test_assert(prv_frames_until_held_again(3000) < 500);
    pbl_test_assert(stub_new_timer_is_scheduled(audio_companion_test_get_hold_timer()));
    // Nothing more leaves until the next one.
    s_data_count = 0;
    prv_feed_both_mics(100);
    pbl_test_assert_eq(s_data_count, 0);
  }
  AudioCompanionSpoolStats spool;
  audio_companion_spool_get_stats(&spool);
  pbl_test_assert_eq(spool.dropped_overflow_frames, 0);
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
PBL_TEST(audio_companion, a_question_is_the_first_mic_alone) {
  prv_start_recording_both_mics();
  s_control_count = 0;
  s_data_count = 0;
  pbl_test_assert(audio_companion_ptt_arm(BUTTON_ID_SELECT, AudioCompanionPttTriggerInApp));
  audio_companion_ptt_commit();
  fake_system_task_callbacks_invoke_pending();
  prv_feed_both_mics(TEST_DRAIN_PUSH_FRAMES);
  uint32_t question_frames = 0;
  for (uint32_t i = 0; i < s_data_count; i++) {
    const uint8_t *data = s_data_notifications[i].data;
    if (data[0] != AudioCompanionDataMsgIdPttAudio) {
      continue;
    }
    AudioCompanionPttAudioHeader header;
    memcpy(&header, data, sizeof(header));
    pbl_test_assert_eq(s_data_notifications[i].length,
                       sizeof(header) +
                           header.frame_count * (sizeof(uint16_t) + (size_t)s_encoded_length));
    question_frames += header.frame_count;
  }
  pbl_test_assert(question_frames > 0);
  pbl_test_assert_eq(prv_sent_frame_size(), 2 * s_encoded_length); // the recording keeps both
}
#endif
#endif

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
// ---- Two-microphone test ----

#define TEST_CLIP_ID         (0x5a5a0001u)
#define TEST_CLIP_BYTES(s)   ((s) * 16000u * 2u * sizeof(int16_t))
#define TEST_DUAL_FRAME      (2 * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES)
#define TEST_FRAMES_A_SECOND (50)

static uint8_t s_expected_clip[TEST_CLIP_BYTES(2)];
static uint32_t s_expected_clip_bytes;

static void prv_run_soonest_timer(void) {
  stub_new_timer_invoke(1);
  fake_system_task_callbacks_invoke_pending();
}

static uint8_t prv_dual_mic_ack(uint8_t token) {
  const CapturedNotification *ack = prv_last_control_msg(AudioCompanionCtrlMsgIdAck);
  pbl_test_assert(ack);
  AudioCompanionAckMsg msg;
  memcpy(&msg, ack->data, sizeof(msg));
  pbl_test_assert_eq(msg.request_token, token);
  return msg.status;
}

static uint8_t prv_dual_mic_request(uint8_t token, uint8_t operation, uint8_t seconds,
                                    uint32_t clip_id, uint32_t offset, uint32_t length) {
  const AudioCompanionDualMicTestMsg msg = {
    .msg_id = AudioCompanionCtrlMsgIdDualMicTest,
    .request_token = token,
    .operation = operation,
    .seconds = seconds,
    .clip_id = clip_id,
    .offset = offset,
    .length = length,
  };
  s_control_count = 0;
  prv_send_control((const uint8_t *)&msg, sizeof(msg));
  return prv_dual_mic_ack(token);
}

static AudioCompanionDualMicStateMsg prv_last_dual_mic_state(void) {
  const CapturedNotification *sent = prv_last_control_msg(AudioCompanionCtrlMsgIdDualMicState);
  pbl_test_assert(sent);
  pbl_test_assert_eq(sent->length, sizeof(AudioCompanionDualMicStateMsg));
  AudioCompanionDualMicStateMsg state;
  memcpy(&state, sent->data, sizeof(state));
  return state;
}

//! Both microphones heard for `frames` frames, each with samples of its own.
static void prv_feed_dual_frames(uint32_t frames) {
  for (uint32_t i = 0; i < frames && s_mic_running; i++) {
    pbl_test_assert_eq(s_dual_mic_buffer_len, TEST_DUAL_FRAME);
    for (size_t j = 0; j < TEST_DUAL_FRAME; j++) {
      s_dual_mic_buffer[j] = (int16_t)((j & 1) ? -(int)(i * 7 + j) : (int)(i * 7 + j));
    }
    if (s_expected_clip_bytes < sizeof(s_expected_clip)) {
      memcpy(s_expected_clip + s_expected_clip_bytes, s_dual_mic_buffer,
             TEST_DUAL_FRAME * sizeof(int16_t));
      s_expected_clip_bytes += TEST_DUAL_FRAME * sizeof(int16_t);
    }
    s_mic_handler(s_dual_mic_buffer, TEST_DUAL_FRAME, s_mic_context);
    fake_system_task_callbacks_invoke_pending();
  }
}

static void prv_record_dual_clip(uint8_t seconds) {
  s_expected_clip_bytes = 0;
  pbl_test_assert_eq(
      prv_dual_mic_request(0x51, AudioCompanionDualMicOpStart, seconds, TEST_CLIP_ID, 0, 0),
      AudioCompanionAckStatusOk);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_last_dual_mic_state().phase, AudioCompanionDualMicPhaseRecording);
  prv_feed_dual_frames(seconds * TEST_FRAMES_A_SECOND);
}

//! Runs the transfer's timer until nothing more is sent, putting the clip together from what
//! arrives. Returns the bytes received; the most notifications one slice sent in `slice_max`.
static uint32_t prv_collect_dual_audio(uint8_t *clip, uint32_t *slice_max) {
  uint32_t received = 0;
  for (int quiet = 0; quiet < 3;) {
    s_data_count = 0;
    stub_new_timer_invoke(1);
    fake_system_task_callbacks_invoke_pending();
    uint32_t in_slice = 0;
    for (uint32_t i = 0; i < s_data_count; i++) {
      const CapturedNotification *sent = &s_data_notifications[i];
      if (sent->data[0] != AudioCompanionDataMsgIdDualMicAudio) {
        continue;
      }
      AudioCompanionDualMicAudioHeader header;
      memcpy(&header, sent->data, sizeof(header));
      pbl_test_assert_eq(header.clip_id, TEST_CLIP_ID);
      pbl_test_assert_eq(sent->length, sizeof(header) + header.length);
      pbl_test_assert_le(sent->length, (size_t)s_effective_mtu - 3);
      memcpy(clip + header.offset, sent->data + sizeof(header), header.length);
      received += header.length;
      in_slice++;
    }
    *slice_max = PBL_MAX(*slice_max, in_slice);
    quiet = in_slice ? 0 : quiet + 1;
  }
  return received;
}

PBL_TEST(audio_companion, dual_mic_clip_is_recorded_and_read_out_whole) {
  prv_start_recording_after_boot_for(false);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);

  prv_record_dual_clip(2);
  const AudioCompanionDualMicStateMsg state = prv_last_dual_mic_state();
  pbl_test_assert_eq(state.phase, AudioCompanionDualMicPhaseReady);
  pbl_test_assert_eq(state.detail, AudioCompanionDualMicDetailComplete);
  pbl_test_assert_eq(state.clip_id, TEST_CLIP_ID);
  pbl_test_assert_eq(state.channels, 2);
  pbl_test_assert_eq(state.sample_rate_hz, 16000);
  pbl_test_assert_eq(state.gain_mdb, 30000);
  pbl_test_assert_eq(state.total_bytes, TEST_CLIP_BYTES(2));
  pbl_test_assert_eq(state.crc32, pbl_crc32(0, s_expected_clip, sizeof(s_expected_clip)));

  static uint8_t s_received[TEST_CLIP_BYTES(2)];
  memset(s_received, 0, sizeof(s_received));
  uint32_t slice_max = 0;
  pbl_test_assert_eq(prv_dual_mic_request(0x52, AudioCompanionDualMicOpRead, 0, TEST_CLIP_ID, 0,
                                          TEST_CLIP_BYTES(1)),
                     AudioCompanionAckStatusOk);
  pbl_test_assert_eq(prv_collect_dual_audio(s_received, &slice_max), TEST_CLIP_BYTES(1));
  // The rest, asked for past the end: only what there is.
  pbl_test_assert_eq(prv_dual_mic_request(0x53, AudioCompanionDualMicOpRead, 0, TEST_CLIP_ID,
                                          TEST_CLIP_BYTES(1), UINT32_MAX),
                     AudioCompanionAckStatusOk);
  pbl_test_assert_eq(prv_collect_dual_audio(s_received, &slice_max), TEST_CLIP_BYTES(1));
  pbl_test_assert_mem_eq(s_received, s_expected_clip, sizeof(s_expected_clip));
  // Room is left in the Bluetooth packet pool for everyone else.
  pbl_test_assert_le(slice_max, 8);
  // The link goes back to its own pace once the clip is out.
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
}

PBL_TEST(audio_companion, dual_mic_clip_leaves_the_recording_an_honest_gap) {
  prv_start_recording_after_boot_for(false);
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  const uint32_t stream_id = prv_current_stream_id();

  pbl_test_assert_eq(
      prv_dual_mic_request(0x51, AudioCompanionDualMicOpStart, 1, TEST_CLIP_ID, 0, 0),
      AudioCompanionAckStatusOk);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientDualMicTest);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedConflict);
  s_uptime_seconds += 1;
  prv_feed_dual_frames(TEST_FRAMES_A_SECOND);
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);

  s_data_count = 0;
  prv_feed_frames(TEST_DRAIN_PUSH_FRAMES);
  AudioCompanionStreamGapMsg gap;
  pbl_test_assert(prv_last_gap_with_reason(AudioCompanionGapReasonMicConflict, &gap));
  pbl_test_assert_eq(gap.stream_id, stream_id);
  pbl_test_assert_eq(gap.missing_frame_count, (1000 - 20) / 20);
}

PBL_TEST(audio_companion, dual_mic_clip_survives_a_dropped_link_and_reports_its_losses) {
  prv_start_recording_after_boot_for(false);
  s_mic_drop_stats = (struct mic_source_drop_stats){.dropped_ms = 100, .xruns = 3};
  s_expected_clip_bytes = 0;
  prv_dual_mic_request(0x51, AudioCompanionDualMicOpStart, 1, TEST_CLIP_ID, 0, 0);
  fake_system_task_callbacks_invoke_pending();
  prv_feed_dual_frames(10);
  s_mic_drop_stats = (struct mic_source_drop_stats){.dropped_ms = 140, .xruns = 4};
  prv_feed_dual_frames(TEST_FRAMES_A_SECOND - 10);

  audio_companion_handle_disconnect();
  fake_system_task_callbacks_invoke_pending();
  prv_subscribe(true, true);
  prv_authenticate();
  pbl_test_assert_eq(prv_dual_mic_request(0x52, AudioCompanionDualMicOpQuery, 0, 0, 0, 0),
                     AudioCompanionAckStatusOk);
  fake_system_task_callbacks_invoke_pending();
  const AudioCompanionDualMicStateMsg state = prv_last_dual_mic_state();
  pbl_test_assert_eq(state.phase, AudioCompanionDualMicPhaseReady);
  // Only what was lost inside the clip counts.
  pbl_test_assert_eq(state.dropped_ms, 40);
  pbl_test_assert_eq(state.overruns, 1);
}

PBL_TEST(audio_companion, dual_mic_clip_is_refused_when_the_mic_is_not_free_to_use) {
  // Not authorized
  audio_companion_set_enabled(true);
  prv_subscribe(true, true);
  const AudioCompanionDualMicTestMsg start = {
    .msg_id = AudioCompanionCtrlMsgIdDualMicTest,
    .request_token = 0x50,
    .operation = AudioCompanionDualMicOpStart,
    .seconds = 1,
    .clip_id = TEST_CLIP_ID,
  };
  prv_send_control((const uint8_t *)&start, sizeof(start));
  pbl_test_assert(prv_last_control_msg(AudioCompanionCtrlMsgIdError));
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientNone);

  prv_authenticate();
  // No length, too long, no name
  pbl_test_assert_eq(
      prv_dual_mic_request(0x51, AudioCompanionDualMicOpStart, 0, TEST_CLIP_ID, 0, 0),
      AudioCompanionAckStatusRejected);
  pbl_test_assert_eq(prv_dual_mic_request(0x52, AudioCompanionDualMicOpStart,
                                          DUAL_MIC_TEST_MAX_SECONDS + 1, TEST_CLIP_ID, 0, 0),
                     AudioCompanionAckStatusRejected);
  pbl_test_assert_eq(prv_dual_mic_request(0x53, AudioCompanionDualMicOpStart, 1, 0, 0, 0),
                     AudioCompanionAckStatusRejected);
  // Background audio is off
  audio_companion_set_enabled(false);
  pbl_test_assert_eq(
      prv_dual_mic_request(0x54, AudioCompanionDualMicOpStart, 1, TEST_CLIP_ID, 0, 0),
      AudioCompanionAckStatusRejected);
  audio_companion_set_enabled(true);
  // Low battery
  prv_low_battery(10);
  pbl_test_assert_eq(
      prv_dual_mic_request(0x55, AudioCompanionDualMicOpStart, 1, TEST_CLIP_ID, 0, 0),
      AudioCompanionAckStatusRejected);
  // Nothing to read
  pbl_test_assert_eq(
      prv_dual_mic_request(0x56, AudioCompanionDualMicOpRead, 0, TEST_CLIP_ID, 0, 100),
      AudioCompanionAckStatusBadState);
}

PBL_TEST(audio_companion, dictation_ends_a_dual_mic_clip_and_what_it_had_is_kept) {
  prv_start_recording_after_boot_for(false);
  prv_dual_mic_request(0x51, AudioCompanionDualMicOpStart, 2, TEST_CLIP_ID, 0, 0);
  fake_system_task_callbacks_invoke_pending();
  prv_feed_dual_frames(20);
  // A second start waits for the first
  pbl_test_assert_eq(
      prv_dual_mic_request(0x52, AudioCompanionDualMicOpStart, 2, TEST_CLIP_ID + 1, 0, 0),
      AudioCompanionAckStatusBadState);

  pbl_test_assert(prv_other_takes_mic(MicClientVoiceDictation));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientVoiceDictation);
  const AudioCompanionDualMicStateMsg state = prv_last_dual_mic_state();
  pbl_test_assert_eq(state.phase, AudioCompanionDualMicPhaseReady);
  pbl_test_assert_eq(state.detail, AudioCompanionDualMicDetailMicTaken);
  pbl_test_assert_eq(state.total_bytes, 20 * TEST_DUAL_FRAME * sizeof(int16_t));
  mic_manager_release(MicClientVoiceDictation);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
}

PBL_TEST(audio_companion, dual_mic_failures_give_everything_back) {
  prv_start_recording_after_boot_for(false);
  pbl_test_assert(!fake_ram_in_use());

  // The memory will not power on: the recording never notices.
  fake_ram_set_get_result(-1);
  prv_dual_mic_request(0x51, AudioCompanionDualMicOpStart, 1, TEST_CLIP_ID, 0, 0);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(prv_last_dual_mic_state().phase, AudioCompanionDualMicPhaseFailed);
  pbl_test_assert_eq(prv_last_dual_mic_state().detail, AudioCompanionDualMicDetailNoMemory);
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
  fake_ram_set_get_result(0);

  // A microphone that never delivers is given up on, and the recording gets it back.
  prv_dual_mic_request(0x52, AudioCompanionDualMicOpStart, 1, TEST_CLIP_ID, 0, 0);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(fake_ram_in_use());
  for (int i = 0; i < 20 && mic_manager_get_owner() == MicClientDualMicTest; i++) {
    stub_new_timer_invoke(1);
    fake_system_task_callbacks_invoke_pending();
  }
  pbl_test_assert_eq(prv_last_dual_mic_state().phase, AudioCompanionDualMicPhaseFailed);
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion, dual_mic_clip_is_erased_when_no_longer_wanted) {
  prv_start_recording_after_boot_for(false);
  prv_record_dual_clip(1);
  pbl_test_assert(fake_ram_in_use());
  pbl_test_assert_eq(
      prv_dual_mic_request(0x52, AudioCompanionDualMicOpDiscard, 0, TEST_CLIP_ID, 0, 0),
      AudioCompanionAckStatusOk);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(
      prv_dual_mic_request(0x53, AudioCompanionDualMicOpRead, 0, TEST_CLIP_ID, 0, 100),
      AudioCompanionAckStatusBadState);

  // Switching recording off stops a clip being recorded, and erases it.
  prv_dual_mic_request(0x54, AudioCompanionDualMicOpStart, 1, TEST_CLIP_ID, 0, 0);
  fake_system_task_callbacks_invoke_pending();
  prv_feed_dual_frames(5);
  audio_companion_set_enabled(false);
  prv_run_soonest_timer();
  pbl_test_assert(!s_mic_running);
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion, dual_mic_start_right_behind_a_discard_still_records) {
  prv_start_recording_after_boot_for(false);
  prv_record_dual_clip(1);
  // Both are handled before anything they queued runs
  const AudioCompanionDualMicTestMsg discard = {
    .msg_id = AudioCompanionCtrlMsgIdDualMicTest,
    .request_token = 0x52,
    .operation = AudioCompanionDualMicOpDiscard,
    .clip_id = TEST_CLIP_ID,
  };
  const AudioCompanionDualMicTestMsg start = {
    .msg_id = AudioCompanionCtrlMsgIdDualMicTest,
    .request_token = 0x53,
    .operation = AudioCompanionDualMicOpStart,
    .seconds = 1,
    .clip_id = TEST_CLIP_ID + 1,
  };
  audio_companion_handle_control_write((const uint8_t *)&discard, sizeof(discard));
  audio_companion_handle_control_write((const uint8_t *)&start, sizeof(start));
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientDualMicTest);
  prv_feed_dual_frames(TEST_FRAMES_A_SECOND);
  pbl_test_assert_eq(prv_last_dual_mic_state().phase, AudioCompanionDualMicPhaseReady);
  pbl_test_assert_eq(prv_last_dual_mic_state().clip_id, TEST_CLIP_ID + 1);
}

PBL_TEST(audio_companion, a_still_watch_does_not_nag_for_the_mic_during_a_dual_mic_clip) {
  audio_companion_set_enabled(true);
  audio_companion_set_silence_mode(AudioCompanionSilenceModeLight);
  prv_subscribe(true, true);
  prv_authenticate();
  prv_feed_silence_frames(1005);
  audio_companion_set_runlevel(RunLevel_Stationary);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStatePausedPowerSave);
  pbl_test_assert(!s_mic_running); // nothing to take the mic from
  prv_dual_mic_request(0x51, AudioCompanionDualMicOpStart, 1, TEST_CLIP_ID, 0, 0);
  fake_system_task_callbacks_invoke_pending();
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientDualMicTest);

  // The wrist moves: the recorder wants the mic and is refused once
  audio_companion_set_runlevel(RunLevel_Normal);
  fake_system_task_callbacks_invoke_pending();
  s_control_count = 0;
  for (int i = 0; i < 5; i++) {
    stub_new_timer_fire(audio_companion_test_get_capture_retry_timer());
    fake_system_task_callbacks_invoke_pending();
  }
  pbl_test_assert_eq(prv_count_control_msgs(AudioCompanionCtrlMsgIdStateChanged), 0);

  prv_feed_dual_frames(TEST_FRAMES_A_SECOND);
  pbl_test_assert_eq(mic_manager_get_owner(), MicClientBackground);
  pbl_test_assert_eq(audio_companion_get_state(), AudioCompanionServiceStateStreaming);
}

PBL_TEST(audio_companion, dual_mic_clip_and_the_memory_check_never_share_the_memory) {
  prv_start_recording_after_boot_for(false);
  prv_record_dual_clip(1);
  // The clip is kept where the check would write
  pbl_test_assert(!audio_companion_memory_trial_start_check());
  pbl_test_assert(!audio_companion_memory_trial_check_running());
  prv_dual_mic_request(0x52, AudioCompanionDualMicOpDiscard, 0, TEST_CLIP_ID, 0, 0);

  // Without a clip the check runs, and with it done a clip can be recorded there again
  pbl_test_assert(audio_companion_memory_trial_start_check());
  while (audio_companion_memory_trial_check_running()) {
    fake_system_task_callbacks_invoke_pending();
  }
  AudioCompanionMemoryTrialStatus status;
  audio_companion_memory_trial_get_status(&status);
  pbl_test_assert_eq(status.check_state, AudioCompanionMemoryCheckPassed);
  prv_record_dual_clip(1);
  pbl_test_assert_eq(prv_last_dual_mic_state().phase, AudioCompanionDualMicPhaseReady);
}

PBL_TEST(audio_companion, dual_mic_transfer_backs_off_and_gives_up_on_a_full_link) {
  prv_start_recording_after_boot_for(false);
  prv_record_dual_clip(1);
  prv_dual_mic_request(0x52, AudioCompanionDualMicOpRead, 0, TEST_CLIP_ID, 0, TEST_CLIP_BYTES(1));
  s_data_count = 0;
  s_notify_data_succeeds = false;
  TimerID send = dual_mic_test_get_send_timer();
  pbl_test_assert(stub_new_timer_fire(send));
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MIN);
  // Refused, it waits past the recording's own turn on the link, which comes every 400 ms
  pbl_test_assert_eq(stub_new_timer_timeout(send), 1000);
  for (int i = 0; i < 50 && stub_new_timer_fire(send); i++) {
  }
  // It ends, and the link is given back rather than kept quick for nobody.
  pbl_test_assert_eq(s_response_time_state, PBL_BT_RESPONSE_TIME_MAX);
  // The clip is still there to ask for again.
  s_notify_data_succeeds = true;
  pbl_test_assert_eq(
      prv_dual_mic_request(0x53, AudioCompanionDualMicOpRead, 0, TEST_CLIP_ID, 0, 1000),
      AudioCompanionAckStatusOk);
}
#endif
