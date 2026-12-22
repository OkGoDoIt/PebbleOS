/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <pbl/kernel/assert.h>
#include <pbl/kernel/fatal.h>
#include <pbl/wire/wire.h>

#include <pebble/applib/music_service.h>
#include <pebble/applib/music_service_private.h>
#include <pebble/core/pebble_tasks.h>
#include <pebble/process_state/app_state/app_state.h>
#include <pebble/services/music.h>
#include <pebble/syscalls.h>

static_assert(MUSIC_SERVICE_BUFFER_LENGTH == MUSIC_BUFFER_LENGTH,
              "Music service buffer lengths must match");

// ----------------------------------------------------------------------------------------------------
//! Events are delivered to apps only: WorkerState must fit CONFIG_WORKER_RAM_RUNTIME_SIZE and has
//! no room left. Workers can still read the state through the getters.
static MusicServiceState *prv_get_state(void) {
  const PebbleTask task = pebble_task_get_current();
  if (task == PebbleTask_App) {
    return app_state_get_music_service_state();
  }
  if (task != PebbleTask_Worker) {
    pbl_panic();
  }
  return nullptr;
}

static void do_handle(void *data, void *context) {
  MusicServiceState *state = prv_get_state();
  PBL_ASSERTN(state && state->handler != nullptr);
  switch (music_event_type(data)) {
    case PebbleMediaEventTypeNowPlayingChanged:
      state->handler(MusicServiceEventNowPlayingChanged);
      break;
    case PebbleMediaEventTypePlaybackStateChanged:
      state->handler(MusicServiceEventPlaybackStateChanged);
      break;
    case PebbleMediaEventTypeVolumeChanged:
      state->handler(MusicServiceEventVolumeChanged);
      break;
    case PebbleMediaEventTypeTrackPosChanged:
      state->handler(MusicServiceEventTrackPositionChanged);
      break;
    case PebbleMediaEventTypeServerConnected:
      state->handler(MusicServiceEventServerConnected);
      break;
    case PebbleMediaEventTypeServerDisconnected:
      state->handler(MusicServiceEventServerDisconnected);
      break;
    case PebbleMediaEventTypeAlbumArtUpdated:
    case PebbleMediaEventTypePhoneAudioReported:
      // Album art and the phone's own audio state are not part of the MusicService SDK surface.
      break;
  }
}

bool music_service_has_now_playing(void) {
  return sys_music_has_now_playing();
}

void music_service_get_now_playing(char *title, char *artist, char *album) {
  sys_music_get_now_playing(title, artist, album);
}

MusicServicePlaybackState music_service_get_playback_state(void) {
  switch (sys_music_get_playback_state()) {
    case MusicPlayStatePlaying:
      return MusicServicePlaybackStatePlaying;
    case MusicPlayStatePaused:
      return MusicServicePlaybackStatePaused;
    case MusicPlayStateForwarding:
      return MusicServicePlaybackStateForwarding;
    case MusicPlayStateRewinding:
      return MusicServicePlaybackStateRewinding;
    case MusicPlayStateUnknown:
    case MusicPlayStateInvalid:
    default:
      return MusicServicePlaybackStateUnknown;
  }
}

bool music_service_get_player_name(char *player_name) {
  return sys_music_get_player_name(player_name);
}

void music_service_get_playback_info(MusicServicePlaybackInfo *playback_info) {
  sys_music_get_playback_info(playback_info);
}

bool music_service_is_command_supported(MusicServiceCommand command) {
  return sys_music_is_command_supported(command);
}

bool music_service_send_command(MusicServiceCommand command) {
  return sys_music_send_command(command);
}

void music_service_subscribe(MusicServiceEventHandler handler) {
  MusicServiceState *state = prv_get_state();
  if (!state) {
    return;
  }
  state->handler = handler;
  pbl_wire_subscribe(&state->subscriber);
}

void music_service_unsubscribe(void) {
  MusicServiceState *state = prv_get_state();
  if (!state) {
    return;
  }
  pbl_wire_unsubscribe(&state->subscriber);
  state->handler = nullptr;
}

void music_service_state_init(MusicServiceState *state) {
  *state = (MusicServiceState){
    .subscriber = {
      .chan = &music_chan,
      .fn = do_handle,
    },
  };
}
