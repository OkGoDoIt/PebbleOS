/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <pebble/services/audio_companion_private.h>

//! Whether this watch is the one being used, for a receiver that has more than one: it moves, a
//! button was pressed, or it came off its charger. The watch reports what it saw and when; which
//! watch to record from is the receiver's decision.

//! How far the watch has to tilt between two checks, a minute apart, to count as moved: the sum
//! over the axes, in milli-g. About six degrees, well above the noise of either accelerometer.
#define PRESENCE_MOVED_MG (100)
//! Checks in a row that moved before the watch counts as in motion. One is a nudge.
#define PRESENCE_MOTION_CHECKS (2)
//! Checks in a row that did not before it counts as still.
#define PRESENCE_STILL_CHECKS (3)
//! Least time between two reports of a button press.
#define PRESENCE_BUTTON_REPORT_INTERVAL_S (60)

typedef struct {
  bool has_sample;
  bool motion_known; //!< two samples have been compared
  bool in_motion;
  bool external_power;
  int16_t x;
  int16_t y;
  int16_t z;
  uint8_t moved_checks;
  uint8_t still_checks;
  uint32_t moved_s; //!< uptime of the last check that moved, 0 if none
  uint32_t button_s;
  uint32_t button_reported_s;
  uint32_t power_s; //!< uptime of the last change of external power, 0 if none
} AudioCompanionPresence;

void audio_companion_presence_reset(AudioCompanionPresence *presence, bool external_power);

//! One check. `vibrated` drops it: the watch's own motor is not a sign that it is worn, and both
//! watches buzz for the same notification.
AudioCompanionPresenceReason audio_companion_presence_note_position(
    AudioCompanionPresence *presence, uint32_t now_s, int16_t x, int16_t y, int16_t z,
    bool vibrated);

AudioCompanionPresenceReason audio_companion_presence_note_button(AudioCompanionPresence *presence,
                                                                  uint32_t now_s);

AudioCompanionPresenceReason audio_companion_presence_note_power(AudioCompanionPresence *presence,
                                                                 uint32_t now_s,
                                                                 bool external_power);

//! Everything but the message id, version, platform and battery.
void audio_companion_presence_fill(const AudioCompanionPresence *presence, uint32_t now_s,
                                   AudioCompanionPresenceReason reason,
                                   AudioCompanionWatchPresenceMsg *msg_out);

//! The receiver asked. Starts the checks the first time, which then run until the next boot, and
//! answers with a report. Any task.
void audio_companion_presence_requested(void);

//! Sends a report to the receiver: always when it asked, otherwise only to a session that wants
//! the changes. Sets the message id and version. False if the link could not take it, so it is
//! worth another try. Implemented by the service.
bool audio_companion_send_watch_presence(const AudioCompanionWatchPresenceMsg *msg);
