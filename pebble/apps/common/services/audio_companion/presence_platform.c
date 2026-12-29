/* SPDX-License-Identifier: Apache-2.0 */

#include "power.h"

#include <pbl/kernel/work.h>
#include <pbl/wire/wire.h>

#include <pebble/core/input_buttons.h>
#include <pebble/services/accel_manager.h>
#include <pebble/services/audio_companion/presence.h>
#include <pebble/services/battery/battery_charger.h>
#include <pebble/services/battery/battery_state.h>
#include <pebble/services/time.h>
#include <pebble/services/vibe_pattern.h>
#include <pebble/system/firmware_metadata.h>

//! The motor, and a watch it shook across a table, settle well within this.
#define VIBRATION_SETTLE_MS (5000)
#define CHECK_INTERVAL_S    (60)

// Everything below is touched on the system task only; the timer and the channels post to it.
static AudioCompanionPresence s_presence;
static bool s_running;
//! A report the link could not take, sent with the next check.
static AudioCompanionPresenceReason s_unsent = AudioCompanionPresenceReasonNone;
static struct pbl_wallclock_work s_check_timer;

static uint32_t prv_now_s(void) {
  const uint32_t now_s = time_get_uptime_seconds();
  return now_s ? now_s : 1; // 0 means never
}

static void prv_report(AudioCompanionPresenceReason reason) {
  if (reason == AudioCompanionPresenceReasonNone) {
    reason = s_unsent;
  }
  if (reason == AudioCompanionPresenceReasonNone) {
    return;
  }
  AudioCompanionWatchPresenceMsg msg;
  audio_companion_presence_fill(&s_presence, prv_now_s(), reason, &msg);
  msg.hw_platform = FIRMWARE_METADATA_HW_PLATFORM;
  msg.battery_percent = battery_get_charge_state().charge_percent;
  s_unsent = audio_companion_send_watch_presence(&msg) ? AudioCompanionPresenceReasonNone : reason;
}

static void prv_check_system_task_cb(void *data) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  audio_companion_power_poll(nullptr);
#endif
  AccelData position;
  AudioCompanionPresenceReason reason = AudioCompanionPresenceReasonNone;
  if (accel_manager_peek(&position) == 0) {
    reason = audio_companion_presence_note_position(
        &s_presence, prv_now_s(), position.x, position.y, position.z,
        vibes_get_time_since_last_vibe_ms() < VIBRATION_SETTLE_MS);
  }
  prv_report(reason);
}

static void prv_check_timer_cb(struct pbl_work *work) {
  pbl_sys_work_call(prv_check_system_task_cb, nullptr);
}

static void prv_button_system_task_cb(void *data) {
  prv_report(audio_companion_presence_note_button(&s_presence, prv_now_s()));
}

static void prv_button_changed(void *data, void *context) {
  if (button_event_unpack(data).down) {
    pbl_sys_work_call(prv_button_system_task_cb, nullptr);
  }
}

static struct pbl_wire_subscriber s_button_subscriber = {
  .chan = &button_chan,
  .fn = prv_button_changed,
};

static void prv_power_system_task_cb(void *data) {
  prv_report(
      audio_companion_presence_note_power(&s_presence, prv_now_s(), battery_is_usb_connected()));
}

static void prv_power_changed(void *data, void *context) {
  pbl_sys_work_call(prv_power_system_task_cb, nullptr);
}

static struct pbl_wire_subscriber s_power_subscriber = {
  .chan = &battery_connection_chan,
  .fn = prv_power_changed,
};

static void prv_requested_system_task_cb(void *data) {
  if (!s_running) {
    s_running = true;
    audio_companion_presence_reset(&s_presence, battery_is_usb_connected());
    pbl_wire_subscribe(&s_button_subscriber);
    pbl_wire_subscribe(&s_power_subscriber);
    pbl_wallclock_work_init(&s_check_timer, prv_check_timer_cb);
    pbl_wallclock_work_start(&pbl_sys_workq_high, &s_check_timer, CHECK_INTERVAL_S, 1);
    prv_check_system_task_cb(nullptr); // the position the next check compares with
  }
  prv_report(AudioCompanionPresenceReasonRequested);
}

void audio_companion_presence_requested(void) {
  pbl_sys_work_call(prv_requested_system_task_cb, nullptr);
}
