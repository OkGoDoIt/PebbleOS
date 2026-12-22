/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl_test.h>
#include <pebble/services/mic_manager.h>
#include <services/mic_manager/mic_source.h>

// Fakes
////////////////////////////////////////////////////////////////
#include <fake_mutex.h>

// Stubs
////////////////////////////////////////////////////////////////
#include <stubs_logging.h>

// Fake mic source
////////////////////////////////////////////////////////////////

static bool s_mic_running;
static int s_start_count;
static int s_stop_count;
static MicDataHandlerCB s_handler;
static int16_t *s_buffer;

bool mic_source_start(MicDataHandlerCB data_handler, void *context, int16_t *audio_buffer,
                      size_t audio_buffer_len) {
  if (s_mic_running) {
    return false;
  }
  s_mic_running = true;
  s_start_count++;
  s_handler = data_handler;
  s_buffer = audio_buffer;
  return true;
}

void mic_source_stop(void) {
  s_mic_running = false;
  s_stop_count++;
  s_handler = nullptr;
  s_buffer = nullptr;
}

// Fake banner
////////////////////////////////////////////////////////////////

static bool s_banner_visible;

void mic_banner_show(void) {
  s_banner_visible = true;
}

void mic_banner_hide(void) {
  s_banner_visible = false;
}

// Clients
////////////////////////////////////////////////////////////////

static int16_t s_dictation_buffer[320];
static int16_t s_app_buffer[160];

static void prv_dictation_handler(int16_t *samples, size_t sample_count, void *context) {
}

static void prv_app_handler(int16_t *samples, size_t sample_count, void *context) {
}

static int s_preempted_count;
static MicClient s_owner_seen_in_preempt;
static bool s_reacquire_in_preempt;
static bool s_reacquire_result;

static void prv_app_preempted(void *context) {
  s_preempted_count++;
  s_owner_seen_in_preempt = mic_manager_get_owner();
  // A client that misbehaves and releases anyway must not affect the new owner
  mic_manager_release(MicClientAppStream);
  if (s_reacquire_in_preempt) {
    s_reacquire_result = mic_manager_acquire(MicClientAppStream, prv_app_handler, nullptr,
                                             s_app_buffer, 160, prv_app_preempted, nullptr);
  }
}

static bool prv_acquire_app(void) {
  return mic_manager_acquire(MicClientAppStream, prv_app_handler, nullptr, s_app_buffer, 160,
                             prv_app_preempted, nullptr);
}

static bool prv_acquire_dictation(void) {
  return mic_manager_acquire(MicClientVoiceDictation, prv_dictation_handler, nullptr,
                             s_dictation_buffer, 320, nullptr, nullptr);
}

static int16_t s_background_buffer[320];
static int s_background_preempted_count;
static int s_background_free_count;

static void prv_background_handler(int16_t *samples, size_t sample_count, void *context) {
}

static void prv_background_preempted(void *context) {
  s_background_preempted_count++;
}

static void prv_background_free(void *context) {
  s_background_free_count++;
}

static bool prv_acquire_background(void) {
  return mic_manager_acquire(MicClientBackground, prv_background_handler, nullptr,
                             s_background_buffer, 320, prv_background_preempted, nullptr);
}

static bool prv_acquire_capture(void) {
  return mic_manager_acquire(MicClientAppCapture, prv_app_handler, nullptr, s_app_buffer, 160,
                             nullptr, nullptr);
}

// Setup
////////////////////////////////////////////////////////////////

PBL_TEST_SETUP(mic_manager) {
  fake_mutex_reset(false);
  s_mic_running = false;
  s_start_count = 0;
  s_stop_count = 0;
  s_handler = nullptr;
  s_buffer = nullptr;
  s_preempted_count = 0;
  s_owner_seen_in_preempt = MicClientNone;
  s_reacquire_in_preempt = false;
  s_reacquire_result = true;
  s_banner_visible = false;
  s_background_preempted_count = 0;
  s_background_free_count = 0;
  mic_manager_init();
  mic_manager_set_background_free_cb(prv_background_free, nullptr);
}

PBL_TEST_TEARDOWN(mic_manager) {
  fake_mutex_assert_all_unlocked();
}

// Tests
////////////////////////////////////////////////////////////////

PBL_TEST(mic_manager, acquire_release) {
  pbl_test_assert_eq(MicClientNone, mic_manager_get_owner());

  pbl_test_assert(prv_acquire_app());
  pbl_test_assert_eq(MicClientAppStream, mic_manager_get_owner());
  pbl_test_assert_eq(1, s_start_count);
  pbl_test_assert(s_handler == prv_app_handler);
  pbl_test_assert(s_buffer == s_app_buffer);

  // Same client twice is refused
  pbl_test_assert(!prv_acquire_app());
  pbl_test_assert_eq(1, s_start_count);

  mic_manager_release(MicClientAppStream);
  pbl_test_assert_eq(MicClientNone, mic_manager_get_owner());
  pbl_test_assert_eq(1, s_stop_count);
  pbl_test_assert(!s_mic_running);

  // Release when not owning is a no-op
  mic_manager_release(MicClientAppStream);
  mic_manager_release(MicClientNone);
  pbl_test_assert_eq(1, s_stop_count);
}

PBL_TEST(mic_manager, invalid_args) {
  pbl_test_assert(!mic_manager_acquire(MicClientNone, prv_app_handler, nullptr, s_app_buffer, 160,
                                       nullptr, nullptr));
  pbl_test_assert(!mic_manager_acquire(MicClientAppStream, nullptr, nullptr, s_app_buffer, 160,
                                       nullptr, nullptr));
  pbl_test_assert(!mic_manager_acquire(MicClientAppStream, prv_app_handler, nullptr, nullptr, 160,
                                       nullptr, nullptr));
  pbl_test_assert(!mic_manager_acquire(MicClientAppStream, prv_app_handler, nullptr, s_app_buffer,
                                       0, nullptr, nullptr));
  pbl_test_assert_eq(0, s_start_count);
}

PBL_TEST(mic_manager, app_refused_while_dictation_owns) {
  pbl_test_assert(prv_acquire_dictation());
  pbl_test_assert(!prv_acquire_app());
  pbl_test_assert_eq(MicClientVoiceDictation, mic_manager_get_owner());
  pbl_test_assert_eq(1, s_start_count);

  // App release while dictation owns changes nothing
  mic_manager_release(MicClientAppStream);
  pbl_test_assert(s_mic_running);
  pbl_test_assert_eq(MicClientVoiceDictation, mic_manager_get_owner());

  mic_manager_release(MicClientVoiceDictation);
  pbl_test_assert_eq(MicClientNone, mic_manager_get_owner());
}

PBL_TEST(mic_manager, dictation_preempts_app) {
  pbl_test_assert(prv_acquire_app());

  pbl_test_assert(prv_acquire_dictation());
  pbl_test_assert_eq(1, s_preempted_count);
  // The app was already released when told, so its own release was a no-op
  pbl_test_assert_eq(MicClientNone, s_owner_seen_in_preempt);
  pbl_test_assert_eq(MicClientVoiceDictation, mic_manager_get_owner());
  pbl_test_assert_eq(2, s_start_count);
  pbl_test_assert_eq(1, s_stop_count);
  pbl_test_assert(s_handler == prv_dictation_handler);
  pbl_test_assert(s_buffer == s_dictation_buffer);

  mic_manager_release(MicClientVoiceDictation);
  pbl_test_assert(!s_mic_running);
}

PBL_TEST(mic_manager, app_cannot_reacquire_during_preempt) {
  pbl_test_assert(prv_acquire_app());
  s_reacquire_in_preempt = true;

  pbl_test_assert(prv_acquire_dictation());
  pbl_test_assert_eq(1, s_preempted_count);
  pbl_test_assert(!s_reacquire_result);
  pbl_test_assert_eq(MicClientVoiceDictation, mic_manager_get_owner());
  pbl_test_assert(s_handler == prv_dictation_handler);
}

PBL_TEST(mic_manager, driver_start_failure) {
  // Simulate the driver being busy outside our control
  s_mic_running = true;
  pbl_test_assert(!prv_acquire_app());
  pbl_test_assert_eq(MicClientNone, mic_manager_get_owner());
}

PBL_TEST(mic_manager, reservation) {
  pbl_test_assert(mic_manager_reserve(MicClientAppStream));
  pbl_test_assert(mic_manager_is_busy());
  pbl_test_assert_eq(MicClientNone, mic_manager_get_owner());
  pbl_test_assert(!mic_manager_reserve(MicClientAppStream));
  // Only an app may reserve
  pbl_test_assert(!mic_manager_reserve(MicClientVoiceDictation));

  // The reserving client acquires, which consumes the reservation
  pbl_test_assert(prv_acquire_app());
  pbl_test_assert(!mic_manager_reserve(MicClientAppStream));
  mic_manager_release(MicClientAppStream);
  pbl_test_assert(!mic_manager_is_busy());

  // Release drops a reservation that never acquired
  pbl_test_assert(mic_manager_reserve(MicClientAppStream));
  mic_manager_release(MicClientAppStream);
  pbl_test_assert(!mic_manager_is_busy());
  // Only the acquired session ran the mic
  pbl_test_assert_eq(1, s_stop_count);
}

PBL_TEST(mic_manager, dictation_ignores_reservation) {
  pbl_test_assert(mic_manager_reserve(MicClientAppStream));
  pbl_test_assert(prv_acquire_dictation());
  pbl_test_assert_eq(MicClientVoiceDictation, mic_manager_get_owner());
  // The app's later acquire fails rather than preempting
  pbl_test_assert(!prv_acquire_app());
  mic_manager_release(MicClientAppStream);
  mic_manager_release(MicClientVoiceDictation);
  pbl_test_assert(!mic_manager_is_busy());
}

PBL_TEST(mic_manager, banner_follows_app_ownership) {
  // A pending reservation doesn't run the mic, so no banner
  pbl_test_assert(mic_manager_reserve(MicClientAppStream));
  pbl_test_assert(!s_banner_visible);
  pbl_test_assert(prv_acquire_app());
  pbl_test_assert(s_banner_visible);
  mic_manager_release(MicClientAppStream);
  pbl_test_assert(!s_banner_visible);

  // Dictation has its own UI
  pbl_test_assert(prv_acquire_app());
  pbl_test_assert(prv_acquire_dictation());
  pbl_test_assert(!s_banner_visible);
  mic_manager_release(MicClientVoiceDictation);
  pbl_test_assert(!s_banner_visible);
}

PBL_TEST(mic_manager, dictation_session_holds_off_apps) {
  mic_manager_set_dictation_active(true);
  pbl_test_assert(mic_manager_is_busy());
  pbl_test_assert(!mic_manager_reserve(MicClientAppStream));
  pbl_test_assert(!prv_acquire_app());
  // Dictation itself still acquires once the phone answers
  pbl_test_assert(prv_acquire_dictation());
  mic_manager_release(MicClientVoiceDictation);
  mic_manager_set_dictation_active(false);
  pbl_test_assert(!mic_manager_is_busy());
  pbl_test_assert(prv_acquire_app());
  mic_manager_release(MicClientAppStream);
}

PBL_TEST(mic_manager, background_yields_to_an_app_and_hears_when_free) {
  pbl_test_assert(prv_acquire_background());
  pbl_test_assert_eq(MicClientBackground, mic_manager_get_owner());
  pbl_test_assert(!mic_manager_is_busy());
  pbl_test_assert(!s_banner_visible);

  pbl_test_assert(prv_acquire_capture());
  pbl_test_assert_eq(1, s_background_preempted_count);
  pbl_test_assert_eq(MicClientAppCapture, mic_manager_get_owner());
  pbl_test_assert(s_buffer == s_app_buffer);
  pbl_test_assert(s_banner_visible);

  // It cannot take the mic back while the app records
  pbl_test_assert(!prv_acquire_background());
  pbl_test_assert_eq(0, s_background_free_count);

  mic_manager_release(MicClientAppCapture);
  pbl_test_assert_eq(1, s_background_free_count);
  pbl_test_assert(prv_acquire_background());
  pbl_test_assert(s_buffer == s_background_buffer);
  pbl_test_assert(!s_banner_visible);
  mic_manager_release(MicClientBackground);
  pbl_test_assert(!s_mic_running);
}

PBL_TEST(mic_manager, dictation_stops_the_background_at_its_start) {
  pbl_test_assert(prv_acquire_background());

  mic_manager_set_dictation_active(true);
  pbl_test_assert_eq(1, s_background_preempted_count);
  pbl_test_assert_eq(MicClientNone, mic_manager_get_owner());
  pbl_test_assert(!s_mic_running);
  pbl_test_assert(!prv_acquire_background());

  pbl_test_assert(prv_acquire_dictation());
  mic_manager_release(MicClientVoiceDictation);
  // The session still holds the mic until it ends
  pbl_test_assert_eq(0, s_background_free_count);
  mic_manager_set_dictation_active(false);
  pbl_test_assert_eq(1, s_background_free_count);
  pbl_test_assert(prv_acquire_background());
  mic_manager_release(MicClientBackground);
}

PBL_TEST(mic_manager, a_held_background_refuses_apps_but_not_dictation) {
  pbl_test_assert(prv_acquire_background());
  mic_manager_set_background_held(true);
  pbl_test_assert(mic_manager_is_busy());
  pbl_test_assert(!prv_acquire_capture());
  pbl_test_assert(!mic_manager_reserve(MicClientAppStream));
  pbl_test_assert_eq(0, s_background_preempted_count);
  pbl_test_assert_eq(MicClientBackground, mic_manager_get_owner());

  pbl_test_assert(prv_acquire_dictation());
  pbl_test_assert_eq(1, s_background_preempted_count);
  mic_manager_set_background_held(false);
  mic_manager_release(MicClientVoiceDictation);
  pbl_test_assert_eq(1, s_background_free_count);
}

PBL_TEST(mic_manager, an_app_reserves_over_the_background) {
  pbl_test_assert(prv_acquire_background());
  pbl_test_assert(mic_manager_reserve(MicClientAppStream));
  // The background keeps recording until the app's start goes through
  pbl_test_assert_eq(MicClientBackground, mic_manager_get_owner());
  pbl_test_assert(s_mic_running);
  // Another app cannot jump the reservation
  pbl_test_assert(!prv_acquire_capture());

  pbl_test_assert(prv_acquire_app());
  pbl_test_assert_eq(1, s_background_preempted_count);
  mic_manager_release(MicClientAppStream);
  pbl_test_assert_eq(1, s_background_free_count);

  // A start that never happens frees the mic too
  pbl_test_assert(mic_manager_reserve(MicClientAppStream));
  pbl_test_assert(!prv_acquire_background());
  mic_manager_release(MicClientAppStream);
  pbl_test_assert_eq(2, s_background_free_count);
}

PBL_TEST(mic_manager, a_background_that_stops_wanting_the_mic_is_not_told) {
  pbl_test_assert(prv_acquire_capture());
  pbl_test_assert(!prv_acquire_background());
  mic_manager_release(MicClientBackground);
  mic_manager_release(MicClientAppCapture);
  pbl_test_assert_eq(0, s_background_free_count);
}

PBL_TEST(mic_manager, a_background_driver_failure_does_not_loop) {
  // The driver is busy outside the manager: nothing will free it, so nobody is told
  s_mic_running = true;
  pbl_test_assert(!prv_acquire_background());
  pbl_test_assert_eq(MicClientNone, mic_manager_get_owner());
  pbl_test_assert_eq(0, s_background_free_count);
}
