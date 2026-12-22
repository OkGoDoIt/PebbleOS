/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "pebble/services/music.h"
#include "pebble/services/music_internal.h"

#include <string.h>

#include <pbl_test.h>
#include <pebble/core/event_loop.h>

// Stubs & Fakes
///////////////////////////////////////////////////////////

#include "fake_rtc.h"
#include "stubs_app_install_manager.h"
#include "stubs_app_manager.h"
#include "stubs_imaging.h"
#include "stubs_logging.h"
#include "stubs_pbl_malloc.h"

void ams_music_disconnect(void) {
}

// Main stands in for itself: the last change posted to it waits here until a test delivers it.
static struct {
  pbl_work_call_fn_t callback;
  void *datum;
} s_posted;

void main_work_call(pbl_work_call_fn_t callback, void *data) {
  s_posted.callback = callback;
  s_posted.datum = data;
}

static void prv_clear_posted(void) {
  s_posted.callback = nullptr;
  s_posted.datum = nullptr;
}

static void prv_assert_posted(PebbleMediaEventType type) {
  pbl_test_assert(s_posted.callback != nullptr);
  pbl_test_assert_eq(music_event_type(s_posted.datum), type);
}

// Helpers
///////////////////////////////////////////////////////////

#define prv_set_title(str)  music_update_track_title(str, strlen(str))
#define prv_set_artist(str) music_update_track_artist(str, strlen(str))
#define prv_set_album(str)  music_update_track_album(str, strlen(str))
#define prv_set_player(str) music_update_player_name(str, strlen(str))

static void prv_set_now_playing(const char *title, const char *artist, const char *album) {
  music_update_now_playing(title, strlen(title), artist, strlen(artist), album, strlen(album));
}

//! The generation is a wrapping uint8_t and the service state is static across the tests in this
//! binary, so every assertion is on the delta rather than an absolute value.
static uint8_t s_generation_mark;

static void prv_mark_generation(void) {
  s_generation_mark = music_get_now_playing_generation();
}

static uint8_t prv_generation_delta(void) {
  return (uint8_t)(music_get_now_playing_generation() - s_generation_mark);
}

//! What Main does with a change before any consumer runs. NowPlayingChanged is
//! coalesced to one in flight until it is taken, so the next update only posts after this.
static void prv_deliver_last_event(void) {
  if (s_posted.callback != nullptr) {
    s_posted.callback(s_posted.datum);
  }
  prv_clear_posted();
}

static void prv_assert_now_playing(const char *title, const char *artist, const char *album) {
  char actual_title[MUSIC_BUFFER_LENGTH];
  char actual_artist[MUSIC_BUFFER_LENGTH];
  char actual_album[MUSIC_BUFFER_LENGTH];
  music_get_now_playing(actual_title, actual_artist, actual_album);
  pbl_test_assert_str_eq(actual_title, title);
  pbl_test_assert_str_eq(actual_artist, artist);
  pbl_test_assert_str_eq(actual_album, album);
}

PBL_TEST_SETUP(music_service) {
  prv_clear_posted();
  fake_rtc_init(0, 0);
  music_init();
  // Start every test from a known, empty track.
  music_update_now_playing(NULL, 0, NULL, 0, NULL, 0);
  prv_deliver_last_event();
  prv_mark_generation();
}

PBL_TEST_TEARDOWN(music_service) {
}

// The bulk path (Pebble Protocol / Android)
///////////////////////////////////////////////////////////

PBL_TEST(music_service, bulk_update_bumps_generation_once_per_track) {
  prv_set_now_playing("Safe & Sound", "Fiji Blue", "Sunkissed");
  pbl_test_assert_eq(prv_generation_delta(), 1);
  prv_assert_now_playing("Safe & Sound", "Fiji Blue", "Sunkissed");

  prv_set_now_playing("Cold Feet", "Fiji Blue", "Sunkissed");
  pbl_test_assert_eq(prv_generation_delta(), 2);
}

PBL_TEST(music_service, bulk_update_with_no_change_does_not_bump) {
  prv_set_now_playing("Safe & Sound", "Fiji Blue", "Sunkissed");
  prv_mark_generation();

  // Phones re-send the current track on reconnect and on unrelated state changes; that is not a
  // new track and must not invalidate the album art we already fetched.
  prv_set_now_playing("Safe & Sound", "Fiji Blue", "Sunkissed");
  pbl_test_assert_eq(prv_generation_delta(), 0);
}

// The per-field path (AMS / iOS)
///////////////////////////////////////////////////////////

PBL_TEST(music_service, each_track_field_bumps_the_generation) {
  prv_set_title("Safe & Sound");
  pbl_test_assert_eq(prv_generation_delta(), 1);

  prv_set_artist("Fiji Blue");
  pbl_test_assert_eq(prv_generation_delta(), 2);

  prv_set_album("Sunkissed");
  pbl_test_assert_eq(prv_generation_delta(), 3);

  prv_assert_now_playing("Safe & Sound", "Fiji Blue", "Sunkissed");
}

PBL_TEST(music_service, unchanged_track_field_does_not_bump) {
  prv_set_title("Safe & Sound");
  prv_set_artist("Fiji Blue");
  prv_mark_generation();

  // AMS re-sends attributes it has already sent (e.g. after a reconnect or a playback state
  // change). Re-fetching album art for each of those would be pure waste.
  prv_set_title("Safe & Sound");
  prv_set_artist("Fiji Blue");
  pbl_test_assert_eq(prv_generation_delta(), 0);
}

PBL_TEST(music_service, player_name_does_not_bump_the_generation) {
  prv_set_title("Safe & Sound");
  prv_mark_generation();

  // The player is not part of the track's identity: switching apps mid-track, or the name simply
  // arriving late, is not a new song.
  prv_set_player("Apple Music");
  pbl_test_assert_eq(prv_generation_delta(), 0);
}

PBL_TEST(music_service, truncated_field_change_below_the_cut_does_not_bump) {
  char long_title[MUSIC_BUFFER_LENGTH + 32];
  memset(long_title, 'a', sizeof(long_title) - 1);
  long_title[sizeof(long_title) - 1] = '\0';
  prv_set_title(long_title);
  prv_mark_generation();

  // Only the bytes we actually keep can differ, so a change past the truncation point is invisible
  // and must not read as a track change.
  long_title[MUSIC_BUFFER_LENGTH + 4] = 'b';
  prv_set_title(long_title);
  pbl_test_assert_eq(prv_generation_delta(), 0);
}

//! The user-visible regression: on iOS the metadata arrives field-by-field, artist first (AMS
//! attribute 0) and title after (attribute 2). Consumers that only re-read when the generation
//! moves - the Quick View music widget, the Music app's album art request - used to see no bump at
//! all here, so they rendered the new artist beside the PREVIOUS track's title and then ignored the
//! title update, leaving the title one track behind for as long as music kept playing.
PBL_TEST(music_service, ams_style_track_change_is_visible_after_every_field) {
  prv_set_artist("Fiji Blue");
  prv_set_album("Sunkissed");
  prv_set_title("Safe & Sound");
  prv_mark_generation();

  // Next track, same artist: the artist is unchanged, so only album and title move the generation.
  prv_set_artist("Fiji Blue");
  pbl_test_assert_eq(prv_generation_delta(), 0);

  prv_set_album("Cold Feet");
  const uint8_t after_album = prv_generation_delta();
  pbl_test_assert_eq(after_album, 1);

  prv_set_title("Cold Feet");
  pbl_test_assert_eq(prv_generation_delta(), 2);

  // Whatever a consumer redrew on the way through, the last bump leaves it reading the new track.
  prv_assert_now_playing("Cold Feet", "Fiji Blue", "Cold Feet");
}

PBL_TEST(music_service, now_playing_changed_event_fires_for_every_field) {
  // The generation gates re-reads, but the event is what wakes the consumers up in the first place,
  // so it must still fire even when nothing changed, once the previous one has been taken.
  prv_set_title("Safe & Sound");
  prv_assert_posted(PebbleMediaEventTypeNowPlayingChanged);
  prv_deliver_last_event();

  prv_set_title("Safe & Sound");
  prv_assert_posted(PebbleMediaEventTypeNowPlayingChanged);
}

PBL_TEST(music_service, track_field_events_coalesce_until_taken) {
  // A burst of per-field AMS updates posts one event, not one per field: they land in the
  // from_kernel queue only KernelMain drains, and filling it resets the watch. The consumer reads
  // the state when it runs, so it still sees every field and the generation still moved.
  prv_set_title("Cold Feet");
  prv_assert_posted(PebbleMediaEventTypeNowPlayingChanged);
  const typeof(s_posted) in_flight = s_posted;
  prv_clear_posted();

  prv_set_artist("Fiji Blue");
  prv_set_album("Sunkissed");
  pbl_test_assert(s_posted.callback == nullptr);
  pbl_test_assert_eq(prv_generation_delta(), 3);
  prv_assert_now_playing("Cold Feet", "Fiji Blue", "Sunkissed");

  // KernelMain takes the one in flight; the next update posts again.
  in_flight.callback(in_flight.datum);
  prv_set_album("Cold Feet");
  prv_assert_posted(PebbleMediaEventTypeNowPlayingChanged);
}
