/* SPDX-License-Identifier: Apache-2.0 */

#include "fake_mutex.h"
#include "fake_ram.h"
#include "stubs_logging.h"

#include <errno.h>
#include <string.h>

#include <pbl/kernel/time.h>
#include <pbl/kernel/work.h>

#include <pbl_test.h>
#include <pebble/services/audio_companion/memory_trial.h>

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
//! Saves that fail before one succeeds; negative for every save failing.
static int s_save_failures;
static int s_saves;

// The background work queue, as a list a test runs by hand and can make refuse new work.
#define MAX_QUEUED_WORK (8)
static pbl_work_call_fn_t s_work[MAX_QUEUED_WORK];
static int s_work_count;
static bool s_work_refused;

bool pbl_sys_work_call(pbl_work_call_fn_t cb, void *data) {
  if (s_work_refused) {
    return false;
  }
  pbl_test_assert(s_work_count < MAX_QUEUED_WORK);
  s_work[s_work_count++] = cb;
  return true;
}

static void prv_run_work(int count) {
  while (count-- > 0 && s_work_count > 0) {
    const pbl_work_call_fn_t cb = s_work[0];
    memmove(&s_work[0], &s_work[1], sizeof(s_work[0]) * (size_t)(--s_work_count));
    cb(NULL);
  }
}

static void prv_run_all_work(void) {
  while (s_work_count > 0) {
    prv_run_work(1);
  }
}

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
  if (s_save_failures != 0) {
    if (s_save_failures > 0) {
      s_save_failures--;
    }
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

static void prv_store(uint8_t version, AudioCompanionMemoryTrialSwitch switch_state,
                      uint16_t armed_error_reboots) {
  s_stored = (AudioCompanionMemoryTrialRecord){
    .version = version,
    .switch_state = switch_state,
    .armed_error_reboots = armed_error_reboots,
  };
  s_have_stored = true;
}

//! Boots, switches the trial on by hand, and captures long enough for it to take the memory.
static void prv_run(void) {
  audio_companion_memory_trial_boot(0, false);
  audio_companion_memory_trial_set_enabled(true);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateRunning);
}

PBL_TEST_SETUP(audio_companion_memory_trial) {
  s_uptime_seconds = 100;
  s_ticks = 0;
  s_tick_step = 0;
  s_have_stored = false;
  s_save_failures = 0;
  s_saves = 0;
  s_work_count = 0;
  s_work_refused = false;
  memset(&s_stored, 0, sizeof(s_stored));
  audio_companion_memory_trial_test_reset();
  memset(&s_fake_ram_state, 0, sizeof(s_fake_ram_state));
  fake_ram_set_get_result(0);
}

PBL_TEST_TEARDOWN(audio_companion_memory_trial) {
  audio_companion_memory_trial_test_reset();
  fake_mutex_reset(true);
}

// ---- The switch ----

PBL_TEST(audio_companion_memory_trial, does_nothing_before_the_boot_decision) {
  prv_store(AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION, AudioCompanionMemoryTrialSwitchOn, 0);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(s_fake_ram_state.power_cycles, 0);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateOff);
}

PBL_TEST(audio_companion_memory_trial, is_off_until_switched_on_by_hand) {
  // A watch that has never had the switch pressed has no record, and that means off.
  audio_companion_memory_trial_boot(7, false);
  pbl_test_assert_eq(s_saves, 0);
  pbl_test_assert(!audio_companion_memory_trial_is_on());
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateOff);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(s_fake_ram_state.power_cycles, 0);

  // Switched on, it remembers the fault count it was switched on at.
  audio_companion_memory_trial_set_enabled(true);
  pbl_test_assert(s_have_stored);
  pbl_test_assert_eq(s_stored.version, AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION);
  pbl_test_assert_eq(s_stored.switch_state, AudioCompanionMemoryTrialSwitchOn);
  pbl_test_assert_eq(s_stored.armed_error_reboots, 7);
  pbl_test_assert(audio_companion_memory_trial_is_on());
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateWaiting);
}

PBL_TEST(audio_companion_memory_trial, an_ordinary_restart_leaves_it_on) {
  prv_store(AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION, AudioCompanionMemoryTrialSwitchOn, 3);
  audio_companion_memory_trial_boot(3, false);
  pbl_test_assert_eq(s_saves, 0); // nothing to write on a boot that changes nothing
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateRunning);
}

PBL_TEST(audio_companion_memory_trial, a_fault_restart_stops_it_until_switched_on_by_hand) {
  prv_store(AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION, AudioCompanionMemoryTrialSwitchOn, 3);

  // Whatever caused the fault, the trial stands down, and writes that down.
  audio_companion_memory_trial_boot(4, true);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateStoppedAfterFault);
  pbl_test_assert_eq(s_stored.switch_state, AudioCompanionMemoryTrialSwitchStoppedAfterFault);
  // It reads as off, so the press that toggles it switches it back on, not off.
  pbl_test_assert(!audio_companion_memory_trial_is_on());
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(s_fake_ram_state.power_cycles, 0);

  // It stays down across further boots, clean or not.
  audio_companion_memory_trial_test_reset();
  audio_companion_memory_trial_boot(4, false);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateStoppedAfterFault);
  audio_companion_memory_trial_test_reset();
  audio_companion_memory_trial_boot(5, true);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateStoppedAfterFault);

  // Switching it on by hand starts over from the count as it stands.
  audio_companion_memory_trial_set_enabled(true);
  pbl_test_assert_eq(s_stored.switch_state, AudioCompanionMemoryTrialSwitchOn);
  pbl_test_assert_eq(s_stored.armed_error_reboots, 5);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateWaiting);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateRunning);
}

PBL_TEST(audio_companion_memory_trial, either_sign_of_a_fault_is_enough) {
  // The boot says it followed a fault, though the trace could not save its count.
  prv_store(AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION, AudioCompanionMemoryTrialSwitchOn, 3);
  audio_companion_memory_trial_boot(3, true);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateStoppedAfterFault);

  // The count moved, though this boot itself was clean: the faulting boot never got this far.
  audio_companion_memory_trial_test_reset();
  prv_store(AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION, AudioCompanionMemoryTrialSwitchOn, 3);
  audio_companion_memory_trial_boot(4, false);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateStoppedAfterFault);
  pbl_test_assert_eq(s_stored.switch_state, AudioCompanionMemoryTrialSwitchStoppedAfterFault);
}

PBL_TEST(audio_companion_memory_trial, a_stop_that_cannot_be_saved_still_holds_this_boot) {
  prv_store(AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION, AudioCompanionMemoryTrialSwitchOn, 3);
  s_save_failures = -1;
  audio_companion_memory_trial_boot(4, true);
  pbl_test_assert_eq(s_saves, 2); // tried, and once more
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateStoppedAfterFault);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());

  // And the moved count keeps it stopped at the next boot, with the record still saying "on".
  audio_companion_memory_trial_test_reset();
  audio_companion_memory_trial_boot(4, false);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateStoppedAfterFault);
}

PBL_TEST(audio_companion_memory_trial, a_lost_record_means_off_not_a_fresh_start) {
  // The record went with whatever restarted the watch. Nothing switches the trial on but a press.
  audio_companion_memory_trial_boot(4, true);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateOff);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert(!s_have_stored);

  audio_companion_memory_trial_test_reset();
  audio_companion_memory_trial_boot(4, false);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateOff);
}

PBL_TEST(audio_companion_memory_trial, a_record_it_cannot_read_means_off) {
  prv_store(AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION + 1, AudioCompanionMemoryTrialSwitchOn, 0);
  audio_companion_memory_trial_boot(0, false);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateOff);

  audio_companion_memory_trial_test_reset();
  prv_store(AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION, 9, 0);
  audio_companion_memory_trial_boot(0, false);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateOff);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion_memory_trial, a_switch_that_cannot_be_saved_is_refused) {
  // A trial that could not record being switched on could not be stopped by a restart either.
  s_save_failures = -1;
  audio_companion_memory_trial_boot(0, false);
  audio_companion_memory_trial_set_enabled(true);
  pbl_test_assert_eq(s_saves, 2);
  pbl_test_assert(!audio_companion_memory_trial_is_on());
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateUnavailable);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());

  // One failed write is not the end of it: the second try is enough.
  s_save_failures = 1;
  audio_companion_memory_trial_set_enabled(true);
  pbl_test_assert(audio_companion_memory_trial_is_on());
  pbl_test_assert_eq(s_stored.switch_state, AudioCompanionMemoryTrialSwitchOn);
}

PBL_TEST(audio_companion_memory_trial, switched_off_by_hand_stays_off_and_lets_go) {
  prv_run();
  pbl_test_assert(fake_ram_in_use());
  audio_companion_memory_trial_set_enabled(false);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(s_stored.switch_state, AudioCompanionMemoryTrialSwitchOff);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateOff);
  prv_feed_frames(WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());

  // And off is what the next boot finds.
  audio_companion_memory_trial_test_reset();
  audio_companion_memory_trial_boot(0, false);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateOff);
}

PBL_TEST(audio_companion_memory_trial, switching_off_takes_effect_even_unsaved) {
  prv_run();
  s_save_failures = -1;
  audio_companion_memory_trial_set_enabled(false);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert(!audio_companion_memory_trial_is_on());
  // The row says the switch could not be saved, since the next boot will find it on.
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateUnavailable);
  prv_feed_frames(WARMUP_FRAMES * 2);
  pbl_test_assert(!fake_ram_in_use());
}

// ---- When it holds the memory ----

PBL_TEST(audio_companion_memory_trial, takes_the_memory_only_after_thirty_seconds_of_audio) {
  audio_companion_memory_trial_boot(0, false);
  audio_companion_memory_trial_set_enabled(true);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES - 1);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateWaiting);
  prv_feed_frames(1);
  pbl_test_assert(fake_ram_in_use());
  const AudioCompanionMemoryTrialStatus status = prv_status();
  pbl_test_assert_eq(status.state, AudioCompanionMemoryTrialStateRunning);
  pbl_test_assert_eq(status.sessions, 1);
  pbl_test_assert_eq(status.ram_bytes, sizeof(s_fake_ram_mem));
}

PBL_TEST(audio_companion_memory_trial, short_listens_never_power_the_memory) {
  // A still watch at night listens for six seconds every two minutes.
  audio_companion_memory_trial_boot(0, false);
  audio_companion_memory_trial_set_enabled(true);
  for (int i = 0; i < 50; i++) {
    audio_companion_memory_trial_capture_started();
    prv_feed_frames(6 * 50);
    audio_companion_memory_trial_capture_stopped();
  }
  pbl_test_assert_eq(s_fake_ram_state.power_cycles, 0);
  pbl_test_assert_eq(prv_status().sessions, 0);
}

PBL_TEST(audio_companion_memory_trial, lets_go_of_the_memory_when_capture_stops) {
  prv_run();
  audio_companion_memory_trial_capture_stopped();
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateWaiting);

  // Frames that arrive with no capture are not its to write.
  const uint64_t written = prv_status().written_bytes;
  prv_feed_frames(100);
  pbl_test_assert(prv_status().written_bytes == written);

  // The next capture warms up again, and is a session of its own.
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  pbl_test_assert(fake_ram_in_use());
  pbl_test_assert_eq(prv_status().sessions, 2);
  pbl_test_assert_eq(prv_status().bad_words, 0);
}

PBL_TEST(audio_companion_memory_trial, memory_that_will_not_power_is_left_alone) {
  fake_ram_set_get_result(-EIO);
  audio_companion_memory_trial_boot(0, false);
  audio_companion_memory_trial_set_enabled(true);
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES * 3);
  pbl_test_assert(!fake_ram_in_use());
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateUnavailable);
  pbl_test_assert(prv_status().written_bytes == 0);

  // It is asked again at the next capture, not on every frame.
  fake_ram_set_get_result(0);
  prv_feed_frames(WARMUP_FRAMES);
  pbl_test_assert(!fake_ram_in_use());
  audio_companion_memory_trial_capture_stopped();
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES);
  pbl_test_assert_eq(prv_status().state, AudioCompanionMemoryTrialStateRunning);
}

// ---- What it writes and reads back ----

PBL_TEST(audio_companion_memory_trial, writes_a_frame_at_a_time_and_reads_every_word_back) {
  prv_run();
  // The frame that completed the warm-up was the first written.
  AudioCompanionMemoryTrialStatus status = prv_status();
  pbl_test_assert(status.written_bytes == WORDS_PER_FRAME * sizeof(uint32_t));
  pbl_test_assert(status.verified_bytes == status.written_bytes); // each read back straight away

  // Three turns of the ring: from the second on, every word is also read before it is replaced.
  const uint32_t frames = (3 * RING_WORDS) / WORDS_PER_FRAME;
  prv_feed_frames(frames);
  status = prv_status();
  pbl_test_assert(status.written_bytes ==
                  (uint64_t)(frames + 1) * WORDS_PER_FRAME * sizeof(uint32_t));
  pbl_test_assert(status.verified_bytes > status.written_bytes + (RING_WORDS * sizeof(uint32_t)));
  pbl_test_assert_eq(status.bad_words, 0);
  pbl_test_assert_eq(s_work_count, 0);
}

PBL_TEST(audio_companion_memory_trial, a_word_that_changed_while_held_is_caught) {
  prv_run();
  // Half a turn in, something flips a bit in a word written at the start.
  prv_feed_frames((RING_WORDS / 2) / WORDS_PER_FRAME);
  pbl_test_assert_eq(prv_status().bad_words, 0);
  uint32_t word;
  memcpy(&word, &s_fake_ram_mem[5 * sizeof(uint32_t)], sizeof(word));
  const uint32_t written = word;
  word ^= 0x00010000;
  memcpy(&s_fake_ram_mem[5 * sizeof(uint32_t)], &word, sizeof(word));

  // Nothing notices until the ring comes back round to it.
  prv_feed_frames((RING_WORDS / 4) / WORDS_PER_FRAME);
  pbl_test_assert_eq(prv_status().bad_words, 0);
  prv_feed_frames(RING_WORDS / WORDS_PER_FRAME);
  const AudioCompanionMemoryTrialStatus status = prv_status();
  pbl_test_assert_eq(status.bad_words, 1);
  pbl_test_assert_eq(status.first_bad_offset, 5 * sizeof(uint32_t));
  pbl_test_assert_eq(status.first_bad_expected, written);
  pbl_test_assert_eq(status.first_bad_found, word);
  pbl_test_assert(status.first_bad_was_held);
  pbl_test_assert_eq(status.first_bad_uptime_s, 100);
  // Said once, off the capture path, and the trial carries on counting.
  pbl_test_assert_eq(s_work_count, 1);
  pbl_test_assert_eq(status.state, AudioCompanionMemoryTrialStateRunning);
}

PBL_TEST(audio_companion_memory_trial, only_the_first_bad_word_raises_an_alert) {
  prv_run();
  prv_feed_frames((RING_WORDS / 2) / WORDS_PER_FRAME);
  memset(&s_fake_ram_mem[0], 0, 16 * sizeof(uint32_t));
  prv_feed_frames((2 * RING_WORDS) / WORDS_PER_FRAME);
  const AudioCompanionMemoryTrialStatus status = prv_status();
  pbl_test_assert_eq(status.bad_words, 16);
  pbl_test_assert_eq(status.first_bad_offset, 0);
  pbl_test_assert_eq(s_work_count, 1);
}

PBL_TEST(audio_companion_memory_trial, a_new_session_does_not_trust_what_the_last_left) {
  prv_run();
  prv_feed_frames((2 * RING_WORDS) / WORDS_PER_FRAME);
  audio_companion_memory_trial_capture_stopped();

  // Powered down between captures, the memory comes back holding anything at all.
  audio_companion_memory_trial_capture_started();
  prv_feed_frames(WARMUP_FRAMES + (2 * RING_WORDS) / WORDS_PER_FRAME);
  pbl_test_assert_eq(s_fake_ram_state.power_cycles, 2);
  pbl_test_assert_eq(prv_status().bad_words, 0);
}

// ---- The hand-run check ----

PBL_TEST(audio_companion_memory_trial, check_writes_a_block_and_reads_it_back) {
  audio_companion_memory_trial_boot(0, false);
  pbl_test_assert_eq(prv_status().check_state, AudioCompanionMemoryCheckNever);
  pbl_test_assert(audio_companion_memory_trial_start_check());
  pbl_test_assert_eq(prv_status().check_state, AudioCompanionMemoryCheckRunning);
  prv_run_all_work();

  const AudioCompanionMemoryTrialStatus status = prv_status();
  pbl_test_assert_eq(status.check_state, AudioCompanionMemoryCheckPassed);
  pbl_test_assert_eq(status.check_bytes, AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES);
  pbl_test_assert_eq(status.check_done_bytes, 2 * AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES);
  pbl_test_assert_eq(status.check_bad_words, 0);
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion_memory_trial, check_runs_in_slices_and_reports_progress) {
  // Each look at the clock moves it past a slice, so every pass does one block and yields.
  s_tick_step = PBL_TICK_HZ / 100;
  pbl_test_assert(audio_companion_memory_trial_start_check());
  prv_run_work(1);
  AudioCompanionMemoryTrialStatus status = prv_status();
  pbl_test_assert_eq(status.check_state, AudioCompanionMemoryCheckRunning);
  pbl_test_assert_eq(status.check_done_bytes, 256 * sizeof(uint32_t));
  pbl_test_assert_eq(s_work_count, 1);
  pbl_test_assert(fake_ram_in_use());

  // A second press while it runs changes nothing.
  pbl_test_assert(!audio_companion_memory_trial_start_check());
  pbl_test_assert_eq(s_work_count, 1);

  prv_run_all_work();
  status = prv_status();
  pbl_test_assert_eq(status.check_state, AudioCompanionMemoryCheckPassed);
  pbl_test_assert(status.check_busy_ms > 0);
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion_memory_trial, check_catches_a_word_that_changed) {
  s_tick_step = PBL_TICK_HZ / 100;
  pbl_test_assert(audio_companion_memory_trial_start_check());
  // Run the whole write pass, one block a slice, then change a word before it is read back.
  prv_run_work(CHECK_WORDS / 256);
  pbl_test_assert_eq(prv_status().check_done_bytes, AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES);
  s_fake_ram_mem[AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES + 4000] ^= 0x40;
  prv_run_all_work();

  const AudioCompanionMemoryTrialStatus status = prv_status();
  pbl_test_assert_eq(status.check_state, AudioCompanionMemoryCheckFailed);
  pbl_test_assert_eq(status.check_bad_words, 1);
  pbl_test_assert(!fake_ram_in_use());

  // And it can be run again.
  pbl_test_assert(audio_companion_memory_trial_start_check());
  prv_run_all_work();
  pbl_test_assert_eq(prv_status().check_state, AudioCompanionMemoryCheckPassed);
}

PBL_TEST(audio_companion_memory_trial, check_leaves_the_ring_alone) {
  prv_run();
  prv_feed_frames((RING_WORDS / 2) / WORDS_PER_FRAME);
  pbl_test_assert(audio_companion_memory_trial_start_check());
  prv_run_all_work();
  pbl_test_assert_eq(prv_status().check_state, AudioCompanionMemoryCheckPassed);
  // The ring still holds the memory, and what it wrote before the check is intact a turn later.
  pbl_test_assert(fake_ram_in_use());
  prv_feed_frames((2 * RING_WORDS) / WORDS_PER_FRAME);
  pbl_test_assert_eq(prv_status().bad_words, 0);
}

PBL_TEST(audio_companion_memory_trial, check_says_so_when_the_memory_will_not_power) {
  fake_ram_set_get_result(-EIO);
  pbl_test_assert(audio_companion_memory_trial_start_check());
  prv_run_all_work();
  pbl_test_assert_eq(prv_status().check_state, AudioCompanionMemoryCheckUnavailable);
  pbl_test_assert(!fake_ram_in_use());
}

PBL_TEST(audio_companion_memory_trial, check_that_cannot_be_queued_gives_the_memory_back) {
  // Refused at the start: nothing has the memory, and the row says so.
  s_work_refused = true;
  pbl_test_assert(!audio_companion_memory_trial_start_check());
  pbl_test_assert_eq(prv_status().check_state, AudioCompanionMemoryCheckUnavailable);
  pbl_test_assert(!fake_ram_in_use());

  // Refused part way through: the slice that could not queue the next one lets go of the memory.
  s_work_refused = false;
  s_tick_step = PBL_TICK_HZ / 100;
  pbl_test_assert(audio_companion_memory_trial_start_check());
  prv_run_work(1);
  pbl_test_assert(fake_ram_in_use());
  s_work_refused = true;
  prv_run_work(1);
  pbl_test_assert_eq(s_work_count, 0);
  pbl_test_assert_eq(prv_status().check_state, AudioCompanionMemoryCheckUnavailable);
  pbl_test_assert(!fake_ram_in_use());

  // And a later press runs it through.
  s_work_refused = false;
  pbl_test_assert(audio_companion_memory_trial_start_check());
  prv_run_all_work();
  pbl_test_assert_eq(prv_status().check_state, AudioCompanionMemoryCheckPassed);
  pbl_test_assert(!fake_ram_in_use());
}
