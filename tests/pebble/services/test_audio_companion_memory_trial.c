/* SPDX-License-Identifier: Apache-2.0 */

#include "clar.h"
#include "fake_mutex.h"
#include "fake_ram.h"
#include "fake_sys_work.h"
#include "services/audio_companion/memory_trial.h"
#include "stubs_logging.h"

#include <errno.h>
#include <string.h>

#include <pbl/kernel/time.h>

// The suite builds the ring at 4 KiB and the check block at 64 KiB (see CMakeLists.txt), so a
// test can go round the ring many times.
#define RING_WORDS      (AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES / sizeof(uint32_t))
#define CHECK_WORDS     (AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES / sizeof(uint32_t))
#define FRAME_BYTES     (25)
#define WORDS_PER_FRAME ((14 + FRAME_BYTES + 3) / 4)
#define WARMUP_FRAMES   (30 * 50)

static uint32_t s_uptime_seconds;
static uint64_t s_ticks;
//! Ticks every reading of the clock moves it on by, so a check slice can be made to end.
static uint64_t s_tick_step;

static AudioCompanionMemoryTrialRecord s_stored;
static bool s_have_stored;
static bool s_save_succeeds;
static int s_saves;

uint32_t time_get_uptime_seconds(void) {
  return s_uptime_seconds;
}

uint64_t pbl_uptime_ticks(void) {
  s_ticks += s_tick_step;
  return s_ticks;
}

bool audio_companion_memory_trial_storage_load(AudioCompanionMemoryTrialRecord *record_out) {
  if (!s_have_stored) {
    return false;
  }
  *record_out = s_stored;
  return true;
}

bool audio_companion_memory_trial_storage_save(const AudioCompanionMemoryTrialRecord *record) {
  s_saves++;
  if (!s_save_succeeds) {
    return false;
  }
  s_stored = *record;
  s_have_stored = true;
  return true;
}

static AudioCompanionMemoryTrialStatus prv_status(void) {
  AudioCompanionMemoryTrialStatus status;
  audio_companion_memory_trial_get_status(&status);
  return status;
}

static void prv_feed_frames(uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    audio_companion_memory_trial_note_frame(FRAME_BYTES);
  }
}

//! Boots with the trial on and capture running long enough for it to have taken the memory.
static void prv_run(void) {
  audio_companion_memory_trial_boot(0);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateRunning);
}

void test_audio_companion_memory_trial__initialize(void) {
  s_uptime_seconds = 100;
  s_ticks = 0;
  s_tick_step = 0;
  s_have_stored = false;
  s_save_succeeds = true;
  s_saves = 0;
  memset(&s_stored, 0, sizeof(s_stored));
  audio_companion_memory_trial_test_reset();
  memset(&s_fake_ram_state, 0, sizeof(s_fake_ram_state));
  fake_ram_set_get_result(0);
}

void test_audio_companion_memory_trial__cleanup(void) {
  audio_companion_memory_trial_test_reset();
  fake_sys_work_callbacks_cleanup();
  fake_mutex_reset(true);
}

// ---- The switch ----

void test_audio_companion_memory_trial__does_nothing_before_the_boot_decision(void) {
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  cl_assert(!fake_ram_in_use());
  cl_assert_equal_i(s_fake_ram_state.power_cycles, 0);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateOff);
}

void test_audio_companion_memory_trial__first_boot_switches_on_and_remembers_the_fault_count(void) {
  audio_companion_memory_trial_boot(7);
  cl_assert(s_have_stored);
  cl_assert_equal_i(s_stored.version, AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION);
  cl_assert_equal_i(s_stored.enabled, 1);
  cl_assert_equal_i(s_stored.armed_error_reboots, 7);
  cl_assert(audio_companion_memory_trial_is_on());
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateWaiting);
}

void test_audio_companion_memory_trial__an_ordinary_restart_leaves_it_on(void) {
  s_stored = (AudioCompanionMemoryTrialRecord){
    .version = AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION,
    .enabled = 1,
    .armed_error_reboots = 3
  };
  s_have_stored = true;
  audio_companion_memory_trial_boot(3);
  cl_assert_equal_i(s_saves, 0); // nothing to write on a boot that changes nothing
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateRunning);
}

void test_audio_companion_memory_trial__a_fault_restart_stops_it_until_switched_on_by_hand(void) {
  s_stored = (AudioCompanionMemoryTrialRecord){
    .version = AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION,
    .enabled = 1,
    .armed_error_reboots = 3
  };
  s_have_stored = true;

  // The fault count moved since it was switched on: whatever caused it, the trial stands down.
  audio_companion_memory_trial_boot(4);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateStoppedAfterFault);
  // It reads as off, so the press that toggles it switches it back on, not off.
  cl_assert(!audio_companion_memory_trial_is_on());
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  cl_assert(!fake_ram_in_use());
  cl_assert_equal_i(s_fake_ram_state.power_cycles, 0);

  // It stays down across further boots, clean or not.
  audio_companion_memory_trial_test_reset();
  audio_companion_memory_trial_boot(4);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateStoppedAfterFault);

  // Switching it on by hand starts over from the count as it stands.
  audio_companion_memory_trial_set_enabled(true);
  cl_assert_equal_i(s_stored.armed_error_reboots, 4);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateWaiting);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateRunning);
}

void test_audio_companion_memory_trial__a_switch_that_cannot_be_saved_stays_off(void) {
  // A trial that could not record being switched on could not be stopped by a restart either.
  s_save_succeeds = false;
  audio_companion_memory_trial_boot(0);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateUnavailable);
  cl_assert(!audio_companion_memory_trial_is_on());
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  cl_assert(!fake_ram_in_use());

  audio_companion_memory_trial_set_enabled(true);
  cl_assert(!audio_companion_memory_trial_is_on());
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateUnavailable);
}

void test_audio_companion_memory_trial__switched_off_by_hand_stays_off_and_lets_go(void) {
  prv_run();
  cl_assert(fake_ram_in_use());
  audio_companion_memory_trial_set_enabled(false);
  cl_assert(!fake_ram_in_use());
  cl_assert_equal_i(s_stored.enabled, 0);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateOff);
  prv_feed_frames(WARMUP_FRAMES * 2);
  cl_assert(!fake_ram_in_use());

  // And off is what the next boot finds.
  audio_companion_memory_trial_test_reset();
  audio_companion_memory_trial_boot(0);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateOff);
}

// ---- When it holds the memory ----

void test_audio_companion_memory_trial__takes_the_memory_only_after_thirty_seconds_of_audio(void) {
  audio_companion_memory_trial_boot(0);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES - 1);
  cl_assert(!fake_ram_in_use());
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateWaiting);
  prv_feed_frames(1);
  cl_assert(fake_ram_in_use());
  const AudioCompanionMemoryTrialStatus status = prv_status();
  cl_assert_equal_i(status.state, AudioCompanionMemoryTrialStateRunning);
  cl_assert_equal_i(status.sessions, 1);
  cl_assert_equal_i(status.ram_bytes, sizeof(s_fake_ram_mem));
}

void test_audio_companion_memory_trial__short_listens_never_power_the_memory(void) {
  // A still watch at night listens for six seconds every two minutes.
  audio_companion_memory_trial_boot(0);
  for (int i = 0; i < 50; i++) {
    audio_companion_memory_trial_capture_started();
    prv_feed_frames(6 * 50);
    audio_companion_memory_trial_capture_stopped();
  }
  cl_assert_equal_i(s_fake_ram_state.power_cycles, 0);
  cl_assert_equal_i(prv_status().sessions, 0);
}

void test_audio_companion_memory_trial__lets_go_of_the_memory_when_capture_stops(void) {
  prv_run();
  audio_companion_memory_trial_capture_stopped();
  cl_assert(!fake_ram_in_use());
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateWaiting);

  // Frames that arrive with no capture are not its to write.
  const uint64_t written = prv_status().written_bytes;
  prv_feed_frames(100);
  cl_assert(prv_status().written_bytes == written);

  // The next capture warms up again, and is a session of its own.
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  cl_assert(fake_ram_in_use());
  cl_assert_equal_i(prv_status().sessions, 2);
  cl_assert_equal_i(prv_status().bad_words, 0);
}

void test_audio_companion_memory_trial__memory_that_will_not_power_is_left_alone(void) {
  fake_ram_set_get_result(-EIO);
  audio_companion_memory_trial_boot(0);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 3);
  cl_assert(!fake_ram_in_use());
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateUnavailable);
  cl_assert(prv_status().written_bytes == 0);

  // It is asked again at the next capture, not on every frame.
  fake_ram_set_get_result(0);
  prv_feed_frames(WARMUP_FRAMES);
  cl_assert(!fake_ram_in_use());
  audio_companion_memory_trial_capture_stopped();
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  cl_assert_equal_i(prv_status().state, AudioCompanionMemoryTrialStateRunning);
}

// ---- What it writes and reads back ----

void test_audio_companion_memory_trial__writes_a_frame_at_a_time_and_reads_every_word_back(void) {
  prv_run();
  // The frame that completed the warm-up was the first written.
  AudioCompanionMemoryTrialStatus status = prv_status();
  cl_assert(status.written_bytes == WORDS_PER_FRAME * sizeof(uint32_t));
  cl_assert(status.verified_bytes == status.written_bytes); // each read back straight away

  // Three turns of the ring: from the second on, every word is also read before it is replaced.
  const uint32_t frames = (3 * RING_WORDS) / WORDS_PER_FRAME;
  prv_feed_frames(frames);
  status = prv_status();
  cl_assert(status.written_bytes == (uint64_t)(frames + 1) * WORDS_PER_FRAME * sizeof(uint32_t));
  cl_assert(status.verified_bytes > status.written_bytes + (RING_WORDS * sizeof(uint32_t)));
  cl_assert_equal_i(status.bad_words, 0);
  cl_assert_equal_i(fake_sys_work_count_callbacks(), 0);
}

void test_audio_companion_memory_trial__a_word_that_changed_while_held_is_caught(void) {
  prv_run();
  // Half a turn in, something flips a bit in a word written at the start.
  prv_feed_frames((RING_WORDS / 2) / WORDS_PER_FRAME);
  cl_assert_equal_i(prv_status().bad_words, 0);
  uint32_t word;
  memcpy(&word, &s_fake_ram_mem[5 * sizeof(uint32_t)], sizeof(word));
  const uint32_t written = word;
  word ^= 0x00010000;
  memcpy(&s_fake_ram_mem[5 * sizeof(uint32_t)], &word, sizeof(word));

  // Nothing notices until the ring comes back round to it.
  prv_feed_frames((RING_WORDS / 4) / WORDS_PER_FRAME);
  cl_assert_equal_i(prv_status().bad_words, 0);
  prv_feed_frames(RING_WORDS / WORDS_PER_FRAME);
  const AudioCompanionMemoryTrialStatus status = prv_status();
  cl_assert_equal_i(status.bad_words, 1);
  cl_assert_equal_i(status.first_bad_offset, 5 * sizeof(uint32_t));
  cl_assert_equal_i(status.first_bad_expected, written);
  cl_assert_equal_i(status.first_bad_found, word);
  cl_assert(status.first_bad_was_held);
  cl_assert_equal_i(status.first_bad_uptime_s, 100);
  // Said once, off the capture path, and the trial carries on counting.
  cl_assert_equal_i(fake_sys_work_count_callbacks(), 1);
  cl_assert_equal_i(status.state, AudioCompanionMemoryTrialStateRunning);
}

void test_audio_companion_memory_trial__only_the_first_bad_word_raises_an_alert(void) {
  prv_run();
  prv_feed_frames((RING_WORDS / 2) / WORDS_PER_FRAME);
  memset(&s_fake_ram_mem[0], 0, 16 * sizeof(uint32_t));
  prv_feed_frames((2 * RING_WORDS) / WORDS_PER_FRAME);
  const AudioCompanionMemoryTrialStatus status = prv_status();
  cl_assert_equal_i(status.bad_words, 16);
  cl_assert_equal_i(status.first_bad_offset, 0);
  cl_assert_equal_i(fake_sys_work_count_callbacks(), 1);
}

void test_audio_companion_memory_trial__a_new_session_does_not_trust_what_the_last_left(void) {
  prv_run();
  prv_feed_frames((2 * RING_WORDS) / WORDS_PER_FRAME);
  audio_companion_memory_trial_capture_stopped();

  // Powered down between captures, the memory comes back holding anything at all.
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES + (2 * RING_WORDS) / WORDS_PER_FRAME);
  cl_assert_equal_i(s_fake_ram_state.power_cycles, 2);
  cl_assert_equal_i(prv_status().bad_words, 0);
}

// ---- The hand-run check ----

void test_audio_companion_memory_trial__check_writes_a_block_and_reads_it_back(void) {
  audio_companion_memory_trial_boot(0);
  cl_assert_equal_i(prv_status().check_state, AudioCompanionMemoryCheckNever);
  cl_assert(audio_companion_memory_trial_start_check());
  cl_assert_equal_i(prv_status().check_state, AudioCompanionMemoryCheckRunning);
  fake_sys_work_callbacks_invoke_pending();

  const AudioCompanionMemoryTrialStatus status = prv_status();
  cl_assert_equal_i(status.check_state, AudioCompanionMemoryCheckPassed);
  cl_assert_equal_i(status.check_bytes, AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES);
  cl_assert_equal_i(status.check_done_bytes, 2 * AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES);
  cl_assert_equal_i(status.check_bad_words, 0);
  cl_assert(!fake_ram_in_use());
}

void test_audio_companion_memory_trial__check_runs_in_slices_and_reports_progress(void) {
  // Each look at the clock moves it past a slice, so every pass does one block and yields.
  s_tick_step = PBL_TICK_HZ / 100;
  cl_assert(audio_companion_memory_trial_start_check());
  fake_sys_work_callbacks_invoke(1);
  AudioCompanionMemoryTrialStatus status = prv_status();
  cl_assert_equal_i(status.check_state, AudioCompanionMemoryCheckRunning);
  cl_assert_equal_i(status.check_done_bytes, 256 * sizeof(uint32_t));
  cl_assert_equal_i(fake_sys_work_count_callbacks(), 1);
  cl_assert(fake_ram_in_use());

  // A second press while it runs changes nothing.
  cl_assert(!audio_companion_memory_trial_start_check());
  cl_assert_equal_i(fake_sys_work_count_callbacks(), 1);

  fake_sys_work_callbacks_invoke_pending();
  status = prv_status();
  cl_assert_equal_i(status.check_state, AudioCompanionMemoryCheckPassed);
  cl_assert(status.check_busy_ms > 0);
  cl_assert(!fake_ram_in_use());
}

void test_audio_companion_memory_trial__check_catches_a_word_that_changed(void) {
  s_tick_step = PBL_TICK_HZ / 100;
  cl_assert(audio_companion_memory_trial_start_check());
  // Run the whole write pass, one block a slice, then change a word before it is read back.
  fake_sys_work_callbacks_invoke(CHECK_WORDS / 256);
  cl_assert_equal_i(prv_status().check_done_bytes, AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES);
  s_fake_ram_mem[AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES + 4000] ^= 0x40;
  fake_sys_work_callbacks_invoke_pending();

  const AudioCompanionMemoryTrialStatus status = prv_status();
  cl_assert_equal_i(status.check_state, AudioCompanionMemoryCheckFailed);
  cl_assert_equal_i(status.check_bad_words, 1);
  cl_assert(!fake_ram_in_use());

  // And it can be run again.
  cl_assert(audio_companion_memory_trial_start_check());
  fake_sys_work_callbacks_invoke_pending();
  cl_assert_equal_i(prv_status().check_state, AudioCompanionMemoryCheckPassed);
}

void test_audio_companion_memory_trial__check_leaves_the_ring_alone(void) {
  prv_run();
  prv_feed_frames((RING_WORDS / 2) / WORDS_PER_FRAME);
  cl_assert(audio_companion_memory_trial_start_check());
  fake_sys_work_callbacks_invoke_pending();
  cl_assert_equal_i(prv_status().check_state, AudioCompanionMemoryCheckPassed);
  // The ring still holds the memory, and what it wrote before the check is intact a turn later.
  cl_assert(fake_ram_in_use());
  prv_feed_frames((2 * RING_WORDS) / WORDS_PER_FRAME);
  cl_assert_equal_i(prv_status().bad_words, 0);
}

void test_audio_companion_memory_trial__check_says_so_when_the_memory_will_not_power(void) {
  fake_ram_set_get_result(-EIO);
  cl_assert(audio_companion_memory_trial_start_check());
  fake_sys_work_callbacks_invoke_pending();
  cl_assert_equal_i(prv_status().check_state, AudioCompanionMemoryCheckUnavailable);
  cl_assert(!fake_ram_in_use());
}
