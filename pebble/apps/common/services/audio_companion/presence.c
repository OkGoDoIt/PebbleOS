/* SPDX-License-Identifier: Apache-2.0 */

#include <stdlib.h>
#include <string.h>

#include <pebble/services/audio_companion/presence.h>

void audio_companion_presence_reset(AudioCompanionPresence *presence, bool external_power) {
  memset(presence, 0, sizeof(*presence));
  presence->external_power = external_power;
}

AudioCompanionPresenceReason audio_companion_presence_note_position(
    AudioCompanionPresence *presence, uint32_t now_s, int16_t x, int16_t y, int16_t z,
    bool vibrated) {
  if (vibrated) {
    presence->has_sample = false;
    return AudioCompanionPresenceReasonNone;
  }
  const bool comparable = presence->has_sample;
  const int moved_mg = abs(x - presence->x) + abs(y - presence->y) + abs(z - presence->z);
  presence->x = x;
  presence->y = y;
  presence->z = z;
  presence->has_sample = true;
  if (!comparable) {
    return AudioCompanionPresenceReasonNone;
  }
  presence->motion_known = true;
  if (moved_mg >= PRESENCE_MOVED_MG) {
    presence->moved_s = now_s;
    presence->still_checks = 0;
    if (presence->moved_checks < PRESENCE_MOTION_CHECKS) {
      presence->moved_checks++;
    }
    if (!presence->in_motion && presence->moved_checks >= PRESENCE_MOTION_CHECKS) {
      presence->in_motion = true;
      return AudioCompanionPresenceReasonMotion;
    }
    return AudioCompanionPresenceReasonNone;
  }
  presence->moved_checks = 0;
  if (presence->still_checks < PRESENCE_STILL_CHECKS) {
    presence->still_checks++;
  }
  if (presence->in_motion && presence->still_checks >= PRESENCE_STILL_CHECKS) {
    presence->in_motion = false;
    return AudioCompanionPresenceReasonStill;
  }
  return AudioCompanionPresenceReasonNone;
}

AudioCompanionPresenceReason audio_companion_presence_note_button(AudioCompanionPresence *presence,
                                                                  uint32_t now_s) {
  presence->button_s = now_s;
  if (presence->button_reported_s != 0 &&
      now_s - presence->button_reported_s < PRESENCE_BUTTON_REPORT_INTERVAL_S) {
    return AudioCompanionPresenceReasonNone;
  }
  presence->button_reported_s = now_s;
  return AudioCompanionPresenceReasonButton;
}

AudioCompanionPresenceReason audio_companion_presence_note_power(AudioCompanionPresence *presence,
                                                                 uint32_t now_s,
                                                                 bool external_power) {
  if (external_power == presence->external_power) {
    return AudioCompanionPresenceReasonNone;
  }
  presence->external_power = external_power;
  presence->power_s = now_s;
  return AudioCompanionPresenceReasonPower;
}

static uint32_t prv_seconds_since(uint32_t now_s, uint32_t then_s) {
  return then_s ? now_s - then_s : AUDIO_COMPANION_PRESENCE_NEVER;
}

void audio_companion_presence_fill(const AudioCompanionPresence *presence, uint32_t now_s,
                                   AudioCompanionPresenceReason reason,
                                   AudioCompanionWatchPresenceMsg *msg_out) {
  *msg_out = (AudioCompanionWatchPresenceMsg){
    .reason = (uint8_t)reason,
    .flags =
        (uint8_t)((presence->external_power ? AUDIO_COMPANION_PRESENCE_FLAG_EXTERNAL_POWER : 0) |
                  (presence->in_motion ? AUDIO_COMPANION_PRESENCE_FLAG_IN_MOTION : 0) |
                  (presence->motion_known ? AUDIO_COMPANION_PRESENCE_FLAG_MOTION_KNOWN : 0)),
    .seconds_since_motion = prv_seconds_since(now_s, presence->moved_s),
    .seconds_since_button = prv_seconds_since(now_s, presence->button_s),
    .seconds_since_power_change = prv_seconds_since(now_s, presence->power_s),
  };
}
