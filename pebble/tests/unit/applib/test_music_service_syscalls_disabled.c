/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <pbl_test.h>
#include <pebble/syscalls.h>

bool alarm_get_next_enabled_alarm(time_t *timestamp_out) {
  (void)timestamp_out;
  return false;
}

PBL_TEST_SETUP(music_service_syscalls_disabled) {
}

PBL_TEST_TEARDOWN(music_service_syscalls_disabled) {
}

PBL_TEST(music_service_syscalls_disabled, returns_empty_state) {
  char title[MUSIC_SERVICE_BUFFER_LENGTH] = "title";
  char artist[MUSIC_SERVICE_BUFFER_LENGTH] = "artist";
  char album[MUSIC_SERVICE_BUFFER_LENGTH] = "album";
  char player_name[MUSIC_SERVICE_BUFFER_LENGTH] = "player";

  pbl_test_assert(!sys_music_has_now_playing());
  sys_music_get_now_playing(title, artist, album);
  pbl_test_assert_str_eq(title, "");
  pbl_test_assert_str_eq(artist, "");
  pbl_test_assert_str_eq(album, "");
  pbl_test_assert_eq(sys_music_get_playback_state(), MusicPlayStateUnknown);
  pbl_test_assert(!sys_music_get_player_name(player_name));
  pbl_test_assert_str_eq(player_name, "");

  MusicServicePlaybackInfo info = {
    .position_ms = 1,
    .duration_ms = 2,
    .playback_rate_percent = 100,
    .playback_state = MusicServicePlaybackStatePlaying,
    .capabilities = MusicServiceCapabilityPlaybackState,
    .volume_percent = 50,
  };
  sys_music_get_playback_info(&info);
  pbl_test_assert_eq(info.position_ms, 0);
  pbl_test_assert_eq(info.duration_ms, 0);
  pbl_test_assert_eq(info.playback_rate_percent, 0);
  pbl_test_assert_eq(info.playback_state, MusicServicePlaybackStateUnknown);
  pbl_test_assert_eq(info.capabilities, 0);
  pbl_test_assert_eq(info.volume_percent, 0);
}

PBL_TEST(music_service_syscalls_disabled, rejects_commands) {
  pbl_test_assert(!sys_music_is_command_supported(MusicServiceCommandPlay));
  pbl_test_assert(!sys_music_send_command(MusicServiceCommandPlay));
}
