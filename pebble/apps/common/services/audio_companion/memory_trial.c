/* SPDX-License-Identifier: Apache-2.0 */

#include <pbl/drivers/ram.h>
#include <pbl/kernel/mutex.h>
#include <pbl/kernel/time.h>
#include <pbl/kernel/work.h>
#include <pbl/logging/logging.h>

#include <pebble/services/audio_companion/dual_mic_test.h>
#include <pebble/services/audio_companion/memory_trial.h>
#include <pebble/services/audio_companion/spool.h>
#include <pebble/services/time.h>

#ifndef UNITTEST
#include <pebble/services/notifications/notifications.h>
#include <pebble/services/timeline/attribute.h>
#include <pebble/services/timeline/item.h>
#endif

#include <inttypes.h>

PBL_LOG_MODULE_DEFINE(service_audio_companion, CONFIG_SERVICE_AUDIO_COMPANION_LOG_LEVEL);

#if !defined(CONFIG_SCRATCH_HEAP_SHARED) && !defined(UNITTEST)
#error "The memory trial lays the external RAM out itself and cannot share it with the scratch heap"
#endif

//! The ring the capture path writes through, at the start of the memory. A megabyte is about nine
//! minutes of spooled audio, so that is how long a word sits before it is read back.
#ifndef AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES
#define AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES (1024U * 1024U)
#endif
//! The block the hand-run check covers, after the ring.
#ifndef AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES
#define AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES (4U * 1024U * 1024U)
#endif

// Both may run while the spool holds audio in its region.
_Static_assert(AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES + AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES <=
                   AUDIO_COMPANION_EXTRAM_SPOOL_OFFSET,
               "the memory trial would write over the spool");

#if defined(CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST) && !defined(UNITTEST)
// A clip lies in the check block, and the two refuse to run while the other holds it. The ring runs
// through either.
_Static_assert(AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES <= DUAL_MIC_TEST_EXTRAM_OFFSET,
               "the memory trial would write over a two-microphone clip");
#endif

//! What the spool adds to each frame (spool.c's record header), so the trial writes at its rate.
#define RECORD_OVERHEAD_BYTES (14U)
//! Spooled frames before the trial takes the memory: 30 s of speech. A stationary listen window is
//! 6 s, so a still watch at night does not power the memory up and down every two minutes.
#define WARMUP_FRAMES (30U * 50U)
//! The check runs in slices on the background work queue, which also dispatches microphone frames
//! and drains the spool: each slice stops after this long so they get their turn.
#define CHECK_SLICE_MS      (8U)
#define CHECK_SLICE_WORDS   (256U)
#define LOG_INTERVAL_S      (60U * 60U)
#define WORD_BYTES          (sizeof(uint32_t))
#define CHECK_PHASE_WRITE   (0U)
#define CHECK_PHASE_VERIFY  (1U)
#define CHECK_PHASE_DONE    (2U)
#define RING_SEED           (0x52494e47U)
#define CHECK_SEED          (0x43484543U)
#define SESSION_SEED_FACTOR (0x85ebca6bU)
#define TURN_SEED_FACTOR    (0x9e3779b9U)

static PBL_MUTEX_DEFINE(s_trial_lock);

// The switch and what it was decided from at boot
static bool s_armed;
static bool s_stopped_after_fault;
static bool s_storage_failed;
static uint16_t s_total_error_reboots;

// The ring
static bool s_capturing;
static uint32_t s_warmup_frames;
static bool s_running;
static bool s_power_failed;
static uintptr_t s_ring_base;
static uint32_t s_ring_words;
static uint32_t s_ring_pos;
static uint32_t s_ring_turn;
static uint32_t s_sessions;
static uint64_t s_written_bytes;
static uint64_t s_verified_bytes;
static uint32_t s_bad_words;
static uint32_t s_first_bad_offset;
static uint32_t s_first_bad_expected;
static uint32_t s_first_bad_found;
static uint32_t s_first_bad_uptime_s;
static bool s_first_bad_was_held;
static bool s_alert_posted;
static uint32_t s_last_log_uptime_s;

// The hand-run check
static AudioCompanionMemoryCheckState s_check_state;
static bool s_check_holds_ram;
static uintptr_t s_check_base;
static uint32_t s_check_words;
static uint32_t s_check_pos;
static uint32_t s_check_phase;
static uint32_t s_check_bad_words;
static uint64_t s_check_busy_ticks;

static uint32_t prv_pattern(uint32_t index, uint32_t seed) {
  return (index * 2654435761U) ^ seed;
}

static uint32_t prv_ring_seed(uint32_t turn) {
  return RING_SEED ^ (s_sessions * SESSION_SEED_FACTOR) ^ (turn * TURN_SEED_FACTOR);
}

//! Powers the memory on if it is off. The caller owns one use of it on success.
static bool prv_take_ram(uintptr_t *base_out, size_t *size_out) {
  if (pbl_ram_get(EXTRAM) != 0) {
    return false;
  }
  pbl_ram_get_region(EXTRAM, base_out, size_out);
  if (*size_out < WORD_BYTES) {
    pbl_ram_put(EXTRAM);
    return false;
  }
  return true;
}

static void prv_post_mismatch_alert(void *data) {
#ifndef UNITTEST
  AttributeList attr_list = {0};
  attribute_list_add_cstring(&attr_list, AttributeIdTitle, "Audio Companion");
  attribute_list_add_cstring(&attr_list, AttributeIdBody,
                             "The memory trial read back something it did not write. "
                             "Settings shows the details.");
  TimelineItem *item = timeline_item_create_with_attributes(
      pbl_realtime(), 0, TimelineItemTypeNotification, LayoutIdNotification, &attr_list, NULL);
  attribute_list_destroy_list(&attr_list);
  if (item) {
    item->header.from_watch = true;
    notifications_add_notification(item);
    timeline_item_destroy(item);
  }
#endif
}

//! @return true the first time anything is wrong this boot, so the caller can say so once
static bool prv_note_bad_locked(uint32_t index, uint32_t expected, uint32_t found, bool held) {
  if (s_bad_words++ > 0) {
    return false;
  }
  s_first_bad_offset = index * (uint32_t)WORD_BYTES;
  s_first_bad_expected = expected;
  s_first_bad_found = found;
  s_first_bad_uptime_s = time_get_uptime_seconds();
  s_first_bad_was_held = held;
  PBL_LOG_ERR("Audio companion memory trial: word at %" PRIu32 " read 0x%08" PRIx32
              ", wrote 0x%08" PRIx32 " (%s)",
              s_first_bad_offset, found, expected, held ? "held" : "fresh");
  return true;
}

static bool prv_start_session_locked(void) {
  uintptr_t base;
  size_t size;
  if (!prv_take_ram(&base, &size)) {
    PBL_LOG_WRN("Audio companion memory trial: the external RAM did not power on");
    return false;
  }
  const size_t ring_bytes = (size < AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES)
                                ? size
                                : AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES;
  s_ring_base = base;
  s_ring_words = (uint32_t)(ring_bytes / WORD_BYTES);
  s_ring_pos = 0;
  s_ring_turn = 0;
  s_sessions++;
  s_running = true;
  s_last_log_uptime_s = time_get_uptime_seconds();
  PBL_LOG_DBG("Audio companion memory trial: started (session %" PRIu32 ")", s_sessions);
  return true;
}

static void prv_stop_session_locked(void) {
  if (!s_running) {
    return;
  }
  s_running = false;
  pbl_ram_put(EXTRAM);
  PBL_LOG_DBG("Audio companion memory trial: stopped; %" PRIu32 " KiB written, %" PRIu32
              " bad words this boot",
              (uint32_t)(s_written_bytes / 1024U), s_bad_words);
}

//! Writes one frame's worth of words. Each is read back before it is overwritten, once the ring
//! has been round, and again straight after its write. @return true if an alert is due
static bool prv_ring_write_locked(uint32_t words) {
  volatile uint32_t *mem = (volatile uint32_t *)s_ring_base;
  bool alert = false;
  for (uint32_t i = 0; i < words; i++) {
    const uint32_t index = s_ring_pos;
    if (s_ring_turn > 0) {
      const uint32_t expected = prv_pattern(index, prv_ring_seed(s_ring_turn - 1));
      const uint32_t found = mem[index];
      s_verified_bytes += WORD_BYTES;
      if (found != expected) {
        alert |= prv_note_bad_locked(index, expected, found, true);
      }
    }
    const uint32_t value = prv_pattern(index, prv_ring_seed(s_ring_turn));
    mem[index] = value;
    s_written_bytes += WORD_BYTES;
    const uint32_t fresh = mem[index];
    s_verified_bytes += WORD_BYTES;
    if (fresh != value) {
      alert |= prv_note_bad_locked(index, value, fresh, false);
    }
    if (++s_ring_pos >= s_ring_words) {
      s_ring_pos = 0;
      s_ring_turn++;
    }
  }
  if (alert && !s_alert_posted) {
    s_alert_posted = true;
    return true;
  }
  return false;
}

//! Writes the switch, once more if the first try fails: a switch that is not on flash is the one
//! thing that could let the trial run again without being asked.
static bool prv_save_switch(const AudioCompanionMemoryTrialRecord *record) {
  return audio_companion_memory_trial_storage_save(record) ||
         audio_companion_memory_trial_storage_save(record);
}

void audio_companion_memory_trial_boot(uint16_t total_error_reboots, bool restarted_on_fault) {
  AudioCompanionMemoryTrialRecord record;
  bool on = false;
  bool stopped = false;
  // No usable record means it was never switched on, or the record was lost: off either way.
  if (audio_companion_memory_trial_storage_load(&record) &&
      record.version == AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION) {
    if (record.switch_state == AudioCompanionMemoryTrialSwitchStoppedAfterFault) {
      stopped = true;
    } else if (record.switch_state == AudioCompanionMemoryTrialSwitchOn) {
      // Two signs of a fault since it was switched on, either of which is enough: this boot's own
      // reason, and the trace's count having moved (which also covers a boot that could not record
      // its verdict below).
      stopped = restarted_on_fault || (record.armed_error_reboots != total_error_reboots);
      on = !stopped;
      if (stopped) {
        // Keep the verdict itself, so it does not rest on the two counts staying apart.
        record.switch_state = AudioCompanionMemoryTrialSwitchStoppedAfterFault;
        (void)prv_save_switch(&record);
      }
    }
  }

  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  s_total_error_reboots = total_error_reboots;
  s_storage_failed = false;
  s_stopped_after_fault = stopped;
  s_armed = on;
  pbl_mutex_unlock(&s_trial_lock);

  if (stopped) {
    PBL_LOG_WRN(
        "Audio companion memory trial: off, the watch restarted on a fault since it was "
        "switched on");
  } else {
    PBL_LOG_INFO("Audio companion memory trial: %s", on ? "on" : "off");
  }
}

void audio_companion_memory_trial_set_enabled(bool enabled) {
  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  const AudioCompanionMemoryTrialRecord record = {
    .version = AUDIO_COMPANION_MEMORY_TRIAL_RECORD_VERSION,
    .switch_state =
        enabled ? AudioCompanionMemoryTrialSwitchOn : AudioCompanionMemoryTrialSwitchOff,
    .armed_error_reboots = s_total_error_reboots,
  };
  pbl_mutex_unlock(&s_trial_lock);

  // Flash, so not under the lock the capture path takes for every frame.
  const bool saved = prv_save_switch(&record);

  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  // Unsaved, "on" is refused: nothing on flash could stop it after a restart. Unsaved, "off"
  // still holds until the next boot, and the row says the switch could not be saved.
  s_storage_failed = !saved;
  s_stopped_after_fault = false;
  s_armed = enabled && saved;
  s_power_failed = false;
  s_warmup_frames = 0;
  if (!s_armed) {
    prv_stop_session_locked();
  }
  pbl_mutex_unlock(&s_trial_lock);
  PBL_LOG_INFO("Audio companion memory trial: switched %s", enabled ? "on" : "off");
}

bool audio_companion_memory_trial_is_on(void) {
  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  const bool on = s_armed;
  pbl_mutex_unlock(&s_trial_lock);
  return on;
}

void audio_companion_memory_trial_capture_started(void) {
  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  s_capturing = true;
  s_warmup_frames = 0;
  s_power_failed = false;
  pbl_mutex_unlock(&s_trial_lock);
}

void audio_companion_memory_trial_capture_stopped(void) {
  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  s_capturing = false;
  prv_stop_session_locked();
  pbl_mutex_unlock(&s_trial_lock);
}

void audio_companion_memory_trial_note_frame(size_t encoded_bytes) {
  bool alert = false;
  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  if (s_armed && s_capturing && !s_power_failed) {
    if (!s_running && (++s_warmup_frames >= WARMUP_FRAMES)) {
      s_power_failed = !prv_start_session_locked();
    }
    if (s_running) {
      const uint32_t words =
          (uint32_t)((RECORD_OVERHEAD_BYTES + encoded_bytes + WORD_BYTES - 1U) / WORD_BYTES);
      alert = prv_ring_write_locked(words);
      const uint32_t now_s = time_get_uptime_seconds();
      if ((now_s - s_last_log_uptime_s) >= LOG_INTERVAL_S) {
        s_last_log_uptime_s = now_s;
        PBL_LOG_INFO("Audio companion memory trial: %" PRIu32 " KiB written, %" PRIu32
                     " KiB read back, %" PRIu32 " bad words",
                     (uint32_t)(s_written_bytes / 1024U), (uint32_t)(s_verified_bytes / 1024U),
                     s_bad_words);
      }
    }
  }
  pbl_mutex_unlock(&s_trial_lock);
  if (alert) {
    // Building a notification allocates; not on the path that dispatches microphone frames.
    pbl_sys_work_call(prv_post_mismatch_alert, NULL);
  }
}

//! The next slice could not be queued, or a clip has the memory: give it back, so it is not left
//! powered with a check that will never finish.
static void prv_abandon_check(void) {
  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  if (s_check_holds_ram) {
    pbl_ram_put(EXTRAM);
    s_check_holds_ram = false;
  }
  s_check_state = AudioCompanionMemoryCheckUnavailable;
  pbl_mutex_unlock(&s_trial_lock);
  PBL_LOG_WRN("Audio companion memory check: could not start");
}

static void prv_check_work(void *data) {
  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  if (s_check_state != AudioCompanionMemoryCheckRunning) {
    pbl_mutex_unlock(&s_trial_lock);
    return;
  }
  if (!s_check_holds_ram) {
    uintptr_t base;
    size_t size;
    if (!prv_take_ram(&base, &size)) {
      s_check_state = AudioCompanionMemoryCheckUnavailable;
      pbl_mutex_unlock(&s_trial_lock);
      PBL_LOG_WRN("Audio companion memory check: the external RAM did not power on");
      return;
    }
    if (size < (AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES + WORD_BYTES)) {
      // Nothing beyond the ring to check without writing over it.
      pbl_ram_put(EXTRAM);
      s_check_state = AudioCompanionMemoryCheckUnavailable;
      pbl_mutex_unlock(&s_trial_lock);
      return;
    }
    const size_t room = size - AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES;
    const size_t bytes = (room < AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES)
                             ? room
                             : AUDIO_COMPANION_MEMORY_TRIAL_CHECK_BYTES;
    s_check_holds_ram = true;
    s_check_base = base + AUDIO_COMPANION_MEMORY_TRIAL_RING_BYTES;
    s_check_words = (uint32_t)(bytes / WORD_BYTES);
  }

  volatile uint32_t *mem = (volatile uint32_t *)s_check_base;
  const uint64_t started = pbl_uptime_ticks();
  const uint64_t slice_ticks = (uint64_t)CHECK_SLICE_MS * PBL_TICK_HZ / 1000U;
  uint64_t elapsed = 0;
  while (s_check_phase < CHECK_PHASE_DONE) {
    uint32_t count = s_check_words - s_check_pos;
    if (count > CHECK_SLICE_WORDS) {
      count = CHECK_SLICE_WORDS;
    }
    for (uint32_t i = 0; i < count; i++) {
      const uint32_t index = s_check_pos + i;
      const uint32_t value = prv_pattern(index, CHECK_SEED);
      if (s_check_phase == CHECK_PHASE_WRITE) {
        mem[index] = value;
      } else if (mem[index] != value) {
        s_check_bad_words++;
      }
    }
    s_check_pos += count;
    if (s_check_pos >= s_check_words) {
      s_check_pos = 0;
      s_check_phase++;
    }
    elapsed = pbl_uptime_ticks() - started;
    if (elapsed >= slice_ticks) {
      break;
    }
  }
  s_check_busy_ticks += elapsed;

  const bool done = (s_check_phase >= CHECK_PHASE_DONE);
  if (done) {
    pbl_ram_put(EXTRAM);
    s_check_holds_ram = false;
    s_check_state = (s_check_bad_words == 0) ? AudioCompanionMemoryCheckPassed
                                             : AudioCompanionMemoryCheckFailed;
    PBL_LOG_INFO("Audio companion memory check: %" PRIu32 " KiB, %" PRIu32 " bad words, %" PRIu32
                 " ms",
                 (uint32_t)(s_check_words * WORD_BYTES / 1024U), s_check_bad_words,
                 (uint32_t)(s_check_busy_ticks * 1000U / PBL_TICK_HZ));
  }
  pbl_mutex_unlock(&s_trial_lock);
  if (!done && !pbl_sys_work_call(prv_check_work, NULL)) {
    prv_abandon_check();
  }
}

bool audio_companion_memory_trial_check_running(void) {
  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  const bool running = (s_check_state == AudioCompanionMemoryCheckRunning);
  pbl_mutex_unlock(&s_trial_lock);
  return running;
}

bool audio_companion_memory_trial_start_check(void) {
  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  if (s_check_state == AudioCompanionMemoryCheckRunning) {
    pbl_mutex_unlock(&s_trial_lock);
    return false;
  }
  s_check_state = AudioCompanionMemoryCheckRunning;
  s_check_pos = 0;
  s_check_phase = CHECK_PHASE_WRITE;
  s_check_bad_words = 0;
  s_check_busy_ticks = 0;
  s_check_words = 0;
  pbl_mutex_unlock(&s_trial_lock);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
  // Asked only now that this one reads as running (dual_mic_test.c, prv_take_ram_locked)
  if (dual_mic_test_holds_clip()) {
    prv_abandon_check();
    return false;
  }
#endif
  if (!pbl_sys_work_call(prv_check_work, NULL)) {
    prv_abandon_check();
    return false;
  }
  return true;
}

void audio_companion_memory_trial_get_status(AudioCompanionMemoryTrialStatus *status_out) {
  if (!status_out) {
    return;
  }
  // Known from the driver's own start-up; asking does not power the memory.
  uintptr_t base;
  size_t size;
  pbl_ram_get_region(EXTRAM, &base, &size);

  pbl_mutex_lock(&s_trial_lock, PBL_FOREVER);
  AudioCompanionMemoryTrialState state;
  if (s_storage_failed) {
    state = AudioCompanionMemoryTrialStateUnavailable;
  } else if (s_stopped_after_fault) {
    state = AudioCompanionMemoryTrialStateStoppedAfterFault;
  } else if (!s_armed) {
    state = AudioCompanionMemoryTrialStateOff;
  } else if (s_power_failed || size == 0) {
    state = AudioCompanionMemoryTrialStateUnavailable;
  } else if (s_running) {
    state = AudioCompanionMemoryTrialStateRunning;
  } else {
    state = AudioCompanionMemoryTrialStateWaiting;
  }
  uint32_t check_done_words = s_check_pos;
  if (s_check_phase == CHECK_PHASE_VERIFY) {
    check_done_words += s_check_words;
  } else if (s_check_phase >= CHECK_PHASE_DONE) {
    check_done_words = 2U * s_check_words;
  }
  *status_out = (AudioCompanionMemoryTrialStatus){
    .state = state,
    .ram_bytes = (uint32_t)size,
    .sessions = s_sessions,
    .written_bytes = s_written_bytes,
    .verified_bytes = s_verified_bytes,
    .bad_words = s_bad_words,
    .first_bad_offset = s_first_bad_offset,
    .first_bad_expected = s_first_bad_expected,
    .first_bad_found = s_first_bad_found,
    .first_bad_uptime_s = s_first_bad_uptime_s,
    .first_bad_was_held = s_first_bad_was_held,
    .check_state = s_check_state,
    .check_bytes = s_check_words * (uint32_t)WORD_BYTES,
    .check_done_bytes = check_done_words * (uint32_t)WORD_BYTES,
    .check_bad_words = s_check_bad_words,
    .check_busy_ms = (uint32_t)(s_check_busy_ticks * 1000U / PBL_TICK_HZ),
  };
  pbl_mutex_unlock(&s_trial_lock);
}

#ifdef UNITTEST
void audio_companion_memory_trial_test_reset(void) {
  if (s_running) {
    pbl_ram_put(EXTRAM);
  }
  if (s_check_holds_ram) {
    pbl_ram_put(EXTRAM);
  }
  s_armed = false;
  s_stopped_after_fault = false;
  s_storage_failed = false;
  s_total_error_reboots = 0;
  s_capturing = false;
  s_warmup_frames = 0;
  s_running = false;
  s_power_failed = false;
  s_ring_base = 0;
  s_ring_words = 0;
  s_ring_pos = 0;
  s_ring_turn = 0;
  s_sessions = 0;
  s_written_bytes = 0;
  s_verified_bytes = 0;
  s_bad_words = 0;
  s_first_bad_offset = 0;
  s_first_bad_expected = 0;
  s_first_bad_found = 0;
  s_first_bad_uptime_s = 0;
  s_first_bad_was_held = false;
  s_alert_posted = false;
  s_last_log_uptime_s = 0;
  s_check_state = AudioCompanionMemoryCheckNever;
  s_check_holds_ram = false;
  s_check_base = 0;
  s_check_words = 0;
  s_check_pos = 0;
  s_check_phase = CHECK_PHASE_WRITE;
  s_check_bad_words = 0;
  s_check_busy_ticks = 0;
}
#endif
