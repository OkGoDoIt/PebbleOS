/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

//! Trial of the external RAM as a place to hold audio.
//!
//! Nothing has ever kept the SiP PSRAM powered and written to for hours on a wrist, so before any
//! recording depends on it this runs the pattern a spool would: while the microphone captures, one
//! record's worth of known words is written per spooled frame into a ring in the external RAM, and
//! every word is read back before it is overwritten a full turn of the ring later. The recording
//! does not use the memory. A check started by hand writes and reads back a larger block.
//!
//! The read a turn later is the one that says the memory held its data. The read straight after a
//! write only says the write was taken, and would say less still if the mapping were ever cached.
//!
//! The trial is off until it is switched on by hand, and stops itself for good after any fault
//! restart until it is switched on by hand again: every failure in the memory's driver is a
//! deliberate restart, and a trial must never be able to turn one into a run of them. Nothing but
//! the switch can start it: a record that is missing, unreadable or of another version means off.

//! How the external RAM is laid out. The trial's ring is at its start and the hand-run check's
//! block follows it (memory_trial.c); the spool's region is the service's (audio_companion.c).
#ifndef AUDIO_COMPANION_EXTRAM_SPOOL_OFFSET
#define AUDIO_COMPANION_EXTRAM_SPOOL_OFFSET (8U * 1024U * 1024U)
#endif
//! Two megabytes is about seventeen minutes of spooled audio.
#ifndef AUDIO_COMPANION_EXTRAM_SPOOL_BYTES
#define AUDIO_COMPANION_EXTRAM_SPOOL_BYTES (2U * 1024U * 1024U)
#endif

typedef enum {
  //! Switched off by hand.
  AudioCompanionMemoryTrialStateOff = 0,
  //! The watch restarted on a fault since the trial was switched on.
  AudioCompanionMemoryTrialStateStoppedAfterFault,
  //! No external RAM, it would not power on, or the switch could not be saved.
  AudioCompanionMemoryTrialStateUnavailable,
  //! Switched on, and the microphone is not capturing (or has only just started).
  AudioCompanionMemoryTrialStateWaiting,
  AudioCompanionMemoryTrialStateRunning,
} AudioCompanionMemoryTrialState;

typedef enum {
  AudioCompanionMemoryCheckNever = 0,
  AudioCompanionMemoryCheckRunning,
  AudioCompanionMemoryCheckPassed,
  AudioCompanionMemoryCheckFailed,
  //! The memory is not there or would not power on, or the check could not be queued.
  AudioCompanionMemoryCheckUnavailable,
} AudioCompanionMemoryCheckState;

typedef struct {
  AudioCompanionMemoryTrialState state;
  //! Size of the external RAM, 0 before anything has powered it or when there is none.
  uint32_t ram_bytes;
  //! Times this boot the trial took the memory, each a power-on unless something else held it.
  uint32_t sessions;
  //! This boot. Verified counts every read-back: at once after a write, and a turn later.
  uint64_t written_bytes;
  uint64_t verified_bytes;
  uint32_t bad_words;
  //! The first wrong word this boot, if bad_words is not 0.
  uint32_t first_bad_offset;
  uint32_t first_bad_expected;
  uint32_t first_bad_found;
  uint32_t first_bad_uptime_s;
  //! True if it was wrong after a turn of the ring, false if straight after its write.
  bool first_bad_was_held;

  AudioCompanionMemoryCheckState check_state;
  uint32_t check_bytes;      //!< size of the block the check covers
  uint32_t check_done_bytes; //!< written plus read back so far, out of twice check_bytes
  uint32_t check_bad_words;
  uint32_t check_busy_ms; //!< time spent writing and reading, without the pauses between slices
} AudioCompanionMemoryTrialStatus;

//! The switch as it is kept across restarts.
typedef enum {
  AudioCompanionMemoryTrialSwitchOff = 0,
  AudioCompanionMemoryTrialSwitchOn = 1,
  //! It was on when the watch restarted on a fault. Only the switch clears this.
  AudioCompanionMemoryTrialSwitchStoppedAfterFault = 2,
} AudioCompanionMemoryTrialSwitch;

//! What survives a restart: the switch, and the fault count it was switched on at.
typedef struct __attribute__((packed)) {
  uint8_t version;
  uint8_t switch_state; //!< AudioCompanionMemoryTrialSwitch
  uint16_t armed_error_reboots;
} AudioCompanionMemoryTrialRecord;

#define AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION (1)

//! memory_trial_storage.c: false when there is no usable record, or it could not be written.
bool audio_companion_memory_trial_storage_load(AudioCompanionMemoryTrialRecord *record_out);
bool audio_companion_memory_trial_storage_save(const AudioCompanionMemoryTrialRecord *record);

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL

//! Once per boot, after the reboot trace has been recorded. Until then the trial does not run.
//! @param total_error_reboots the trace's running count of fault restarts
//! @param restarted_on_fault whether this boot followed a fault restart
void audio_companion_memory_trial_boot(uint16_t total_error_reboots, bool restarted_on_fault);

//! The switch on the settings screen. Switching on starts over from the current fault count.
void audio_companion_memory_trial_set_enabled(bool enabled);
//! Whether the trial may run: switched on, and not stopped by a fault restart since. A trial that
//! stopped itself reads as off, so the same press that would switch it off switches it back on.
bool audio_companion_memory_trial_is_on(void);

//! The microphone really started, or stopped (released, taken, or failed). Any task; must not be
//! called with the service lock held, since stopping may wait for a frame being written.
void audio_companion_memory_trial_capture_started(void);
void audio_companion_memory_trial_capture_stopped(void);

//! One frame went into the spool. Called on the task that dispatches microphone frames.
void audio_companion_memory_trial_note_frame(size_t encoded_bytes);

//! Starts the hand-run check. False if one is already running.
bool audio_companion_memory_trial_start_check(void);

void audio_companion_memory_trial_get_status(AudioCompanionMemoryTrialStatus *status_out);

#ifdef UNITTEST
void audio_companion_memory_trial_test_reset(void);
#endif

#else // !CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL

static inline void audio_companion_memory_trial_boot(uint16_t total_error_reboots,
                                                     bool restarted_on_fault) {
}
static inline void audio_companion_memory_trial_capture_started(void) {
}
static inline void audio_companion_memory_trial_capture_stopped(void) {
}
static inline void audio_companion_memory_trial_note_frame(size_t encoded_bytes) {
}
static inline bool audio_companion_memory_trial_is_on(void) {
  return false;
}

#endif // CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
