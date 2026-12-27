/* SPDX-License-Identifier: Apache-2.0 */

#include <fake_work.h>
#include <pbl_test.h>
#include <pebble/core/input_buttons.h>
#include <pebble/services/accel_manager.h>
#include <pebble/services/audio_companion/presence.h>
#include <pebble/services/battery/battery_charger.h>
#include <pebble/services/battery/battery_state.h>
#include <pebble/services/time.h>
#include <pebble/services/vibe_pattern.h>

// ---- fakes -------------------------------------------------------------------

PBL_WIRE_CHANNEL_DEFINE(button_chan);
PBL_WIRE_CHANNEL_DEFINE(battery_connection_chan);

static struct pbl_wire_subscriber *s_button_subscriber;
static struct pbl_wire_subscriber *s_power_subscriber;
static AccelData s_position = {.z = -1000};
static bool s_usb_connected;
static uint32_t s_uptime_s = 500;
static uint32_t s_since_vibe_ms = UINT32_MAX;
static bool s_link_busy;
static AudioCompanionWatchPresenceMsg s_sent;
static int s_sent_count;

void pbl_wire_subscribe(struct pbl_wire_subscriber *subscriber) {
  if (subscriber->chan == &button_chan) {
    pbl_test_assert(!s_button_subscriber);
    s_button_subscriber = subscriber;
  } else {
    pbl_test_assert(!s_power_subscriber);
    s_power_subscriber = subscriber;
  }
}

int accel_manager_peek(AccelData *accel_data) {
  *accel_data = s_position;
  return 0;
}

bool battery_is_usb_connected(void) {
  return s_usb_connected;
}

BatteryChargeState battery_get_charge_state(void) {
  return (BatteryChargeState){.charge_percent = 64};
}

uint32_t time_get_uptime_seconds(void) {
  return s_uptime_s;
}

uint32_t vibes_get_time_since_last_vibe_ms(void) {
  return s_since_vibe_ms;
}

bool pbl_sys_work_call(pbl_work_call_fn_t callback, void *data) {
  callback(data);
  return true;
}

bool audio_companion_send_watch_presence(const AudioCompanionWatchPresenceMsg *msg) {
  if (s_link_busy) {
    return false;
  }
  s_sent = *msg;
  s_sent_count++;
  return true;
}

// ---- helpers -----------------------------------------------------------------

static void prv_minutes(uint32_t n) {
  while (n-- > 0U) {
    s_uptime_s += 60;
    fake_wallclock_work_advance(60U, 1U);
  }
}

static void prv_moving_minutes(uint32_t n) {
  while (n-- > 0U) {
    s_position.x = s_position.x ? 0 : PRESENCE_MOVED_MG;
    prv_minutes(1);
  }
}

static void prv_press(bool down) {
  s_button_subscriber->fn((void *)(uintptr_t)(BUTTON_ID_SELECT | (down ? 1u << 8 : 0)), nullptr);
}

static void prv_set_power(bool connected) {
  s_usb_connected = connected;
  s_power_subscriber->fn(nullptr, nullptr);
}

// The watch starts looking once per boot, so each test begins from a watch that has lain still for
// longer than any of the limits.
PBL_TEST_SETUP(audio_companion_presence) {
  s_link_busy = false;
  s_since_vibe_ms = UINT32_MAX;
  audio_companion_presence_requested();
  prv_set_power(false);
  prv_minutes(PRESENCE_STILL_CHECKS + 1);
  s_sent_count = 0;
}

// ---- tests -------------------------------------------------------------------

PBL_TEST(audio_companion_presence, a_request_is_answered_with_what_is_known) {
  audio_companion_presence_requested();
  pbl_test_assert_eq(s_sent_count, 1);
  pbl_test_assert_eq(s_sent.reason, AudioCompanionPresenceReasonRequested);
  pbl_test_assert_eq(s_sent.flags, AUDIO_COMPANION_PRESENCE_FLAG_MOTION_KNOWN);
  pbl_test_assert_eq(s_sent.battery_percent, 64);
}

PBL_TEST(audio_companion_presence, a_watch_lying_still_says_nothing) {
  prv_minutes(120);
  pbl_test_assert_eq(s_sent_count, 0);
}

PBL_TEST(audio_companion_presence, picking_the_watch_up_is_reported_once_and_a_nudge_is_not) {
  prv_moving_minutes(1);
  prv_minutes(5);
  pbl_test_assert_eq(s_sent_count, 0);

  prv_moving_minutes(10);
  pbl_test_assert_eq(s_sent_count, 1);
  pbl_test_assert_eq(s_sent.reason, AudioCompanionPresenceReasonMotion);
  pbl_test_assert(s_sent.flags & AUDIO_COMPANION_PRESENCE_FLAG_IN_MOTION);
  pbl_test_assert_eq(s_sent.seconds_since_motion, 0);
}

PBL_TEST(audio_companion_presence, a_pause_in_moving_is_not_being_put_down) {
  prv_moving_minutes(2);
  s_sent_count = 0;
  prv_minutes(PRESENCE_STILL_CHECKS - 1);
  prv_moving_minutes(1);
  pbl_test_assert_eq(s_sent_count, 0);

  prv_minutes(PRESENCE_STILL_CHECKS);
  pbl_test_assert_eq(s_sent_count, 1);
  pbl_test_assert_eq(s_sent.reason, AudioCompanionPresenceReasonStill);
  pbl_test_assert(!(s_sent.flags & AUDIO_COMPANION_PRESENCE_FLAG_IN_MOTION));
  pbl_test_assert_eq(s_sent.seconds_since_motion, PRESENCE_STILL_CHECKS * 60);
}

PBL_TEST(audio_companion_presence, its_own_vibration_is_not_motion) {
  // A notification a minute, each shaking the watch across the table.
  s_since_vibe_ms = 1000;
  prv_moving_minutes(10);
  // The first quiet check has nothing to compare with: the watch may lie differently now.
  s_since_vibe_ms = UINT32_MAX;
  prv_moving_minutes(1);
  prv_minutes(5);
  pbl_test_assert_eq(s_sent_count, 0);
}

PBL_TEST(audio_companion_presence, power_is_reported_when_it_changes) {
  prv_set_power(true);
  pbl_test_assert_eq(s_sent_count, 1);
  pbl_test_assert_eq(s_sent.reason, AudioCompanionPresenceReasonPower);
  pbl_test_assert(s_sent.flags & AUDIO_COMPANION_PRESENCE_FLAG_EXTERNAL_POWER);
  pbl_test_assert_eq(s_sent.seconds_since_power_change, 0);
  prv_set_power(true);
  pbl_test_assert_eq(s_sent_count, 1);

  s_uptime_s += 45;
  audio_companion_presence_requested();
  pbl_test_assert_eq(s_sent.seconds_since_power_change, 45);
}

PBL_TEST(audio_companion_presence, buttons_are_reported_at_most_once_a_minute) {
  s_uptime_s += PRESENCE_BUTTON_REPORT_INTERVAL_S;
  prv_press(true);
  prv_press(false);
  pbl_test_assert_eq(s_sent_count, 1);
  pbl_test_assert_eq(s_sent.reason, AudioCompanionPresenceReasonButton);
  s_uptime_s += PRESENCE_BUTTON_REPORT_INTERVAL_S - 1;
  prv_press(true);
  pbl_test_assert_eq(s_sent_count, 1);
  audio_companion_presence_requested();
  pbl_test_assert_eq(s_sent.seconds_since_button, 0); // counted all the same
  s_uptime_s += 1;
  prv_press(true);
  pbl_test_assert_eq(s_sent_count, 3);
}

PBL_TEST(audio_companion_presence, a_report_the_link_could_not_take_goes_with_the_next_check) {
  s_link_busy = true;
  prv_moving_minutes(2);
  pbl_test_assert_eq(s_sent_count, 0);
  s_link_busy = false;
  prv_moving_minutes(1);
  pbl_test_assert_eq(s_sent_count, 1);
  pbl_test_assert_eq(s_sent.reason, AudioCompanionPresenceReasonMotion);
  prv_moving_minutes(3);
  pbl_test_assert_eq(s_sent_count, 1);
}

PBL_TEST(audio_companion_presence, what_never_happened_has_no_age) {
  AudioCompanionPresence fresh;
  AudioCompanionWatchPresenceMsg msg;
  audio_companion_presence_reset(&fresh, true);
  audio_companion_presence_fill(&fresh, 90, AudioCompanionPresenceReasonRequested, &msg);
  pbl_test_assert_eq(msg.flags, AUDIO_COMPANION_PRESENCE_FLAG_EXTERNAL_POWER);
  pbl_test_assert_eq(msg.seconds_since_motion, AUDIO_COMPANION_PRESENCE_NEVER);
  pbl_test_assert_eq(msg.seconds_since_button, AUDIO_COMPANION_PRESENCE_NEVER);
  pbl_test_assert_eq(msg.seconds_since_power_change, AUDIO_COMPANION_PRESENCE_NEVER);
}
