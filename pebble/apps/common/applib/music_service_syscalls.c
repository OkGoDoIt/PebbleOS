/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <pbl/kernel/syscall.h>

#include <pebble/applib/music_service.h>
#include <pebble/services/music.h>
#include <pebble/syscalls.h>

PBL_SYSCALL(bool, sys_music_has_now_playing) {
#ifdef CONFIG_SERVICE_MUSIC
  return music_has_now_playing();
#else
  return false;
#endif
}

PBL_SYSCALL(void, sys_music_get_now_playing, (OUT_BUF, char *, title, MUSIC_SERVICE_BUFFER_LENGTH),
            (OUT_BUF, char *, artist, MUSIC_SERVICE_BUFFER_LENGTH),
            (OUT_BUF, char *, album, MUSIC_SERVICE_BUFFER_LENGTH)) {
#ifdef CONFIG_SERVICE_MUSIC
  music_get_now_playing(title, artist, album);
#else
  title[0] = '\0';
  artist[0] = '\0';
  album[0] = '\0';
#endif
}

PBL_SYSCALL(MusicPlayState, sys_music_get_playback_state) {
#ifdef CONFIG_SERVICE_MUSIC
  return music_get_playback_state();
#else
  return MusicPlayStateUnknown;
#endif
}

#ifdef CONFIG_SERVICE_MUSIC
static MusicServicePlaybackState prv_public_playback_state(MusicPlayState state) {
  switch (state) {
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
#endif

PBL_SYSCALL(bool, sys_music_get_player_name,
            (OUT_BUF, char *, player_name, MUSIC_SERVICE_BUFFER_LENGTH)) {
#ifdef CONFIG_SERVICE_MUSIC
  return music_get_player_name(player_name);
#else
  player_name[0] = '\0';
  return false;
#endif
}

PBL_SYSCALL(void, sys_music_get_playback_info, (OUT, MusicServicePlaybackInfo *, playback_info)) {
  *playback_info = (MusicServicePlaybackInfo){
    .playback_state = MusicServicePlaybackStateUnknown,
  };

#ifdef CONFIG_SERVICE_MUSIC
  if (music_is_playback_state_reporting_supported()) {
    playback_info->capabilities |= MusicServiceCapabilityPlaybackState;
    playback_info->playback_state = prv_public_playback_state(music_get_playback_state());
    playback_info->playback_rate_percent = music_get_playback_rate_percent();
  }
  if (music_is_progress_reporting_supported()) {
    playback_info->capabilities |= MusicServiceCapabilityProgress;
    music_get_pos(&playback_info->position_ms, &playback_info->duration_ms);
  }
  if (music_is_volume_reporting_supported()) {
    playback_info->capabilities |= MusicServiceCapabilityVolume;
    playback_info->volume_percent = music_get_volume_percent();
  }
#endif
}

#ifdef CONFIG_SERVICE_MUSIC
static MusicCommand prv_private_music_command(MusicServiceCommand command) {
  switch (command) {
    case MusicServiceCommandPlay:
      return MusicCommandPlay;
    case MusicServiceCommandPause:
      return MusicCommandPause;
    case MusicServiceCommandTogglePlayPause:
      return MusicCommandTogglePlayPause;
    case MusicServiceCommandNextTrack:
      return MusicCommandNextTrack;
    case MusicServiceCommandPreviousTrack:
      return MusicCommandPreviousTrack;
    case MusicServiceCommandVolumeUp:
      return MusicCommandVolumeUp;
    case MusicServiceCommandVolumeDown:
      return MusicCommandVolumeDown;
    case MusicServiceCommandAdvanceRepeatMode:
      return MusicCommandAdvanceRepeatMode;
    case MusicServiceCommandAdvanceShuffleMode:
      return MusicCommandAdvanceShuffleMode;
    case MusicServiceCommandSkipForward:
      return MusicCommandSkipForward;
    case MusicServiceCommandSkipBackward:
      return MusicCommandSkipBackward;
    case MusicServiceCommandLike:
      return MusicCommandLike;
    case MusicServiceCommandDislike:
      return MusicCommandDislike;
    case MusicServiceCommandBookmark:
      return MusicCommandBookmark;
    default:
      return NumMusicCommand;
  }
}
#endif

PBL_SYSCALL(bool, sys_music_is_command_supported, (VAL, MusicServiceCommand, command)) {
#ifdef CONFIG_SERVICE_MUSIC
  const MusicCommand private_command = prv_private_music_command(command);
  return private_command != NumMusicCommand && music_is_command_supported(private_command);
#else
  return false;
#endif
}

PBL_SYSCALL(bool, sys_music_send_command, (VAL, MusicServiceCommand, command)) {
#ifdef CONFIG_SERVICE_MUSIC
  const MusicCommand private_command = prv_private_music_command(command);
  if (private_command == NumMusicCommand || !music_is_command_supported(private_command)) {
    return false;
  }
  music_command_send(private_command);
  return true;
#else
  return false;
#endif
}
