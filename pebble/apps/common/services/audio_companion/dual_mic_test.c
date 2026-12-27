/* SPDX-License-Identifier: Apache-2.0 */

#include <inttypes.h>
#include <string.h>

#include <pbl/bluetooth/audio_companion.h>
#include <pbl/crc/crc.h>
#include <pbl/drivers/audio.h>
#include <pbl/drivers/ram.h>
#include <pbl/kernel/malloc.h>
#include <pbl/kernel/mutex.h>
#include <pbl/kernel/time.h>
#include <pbl/kernel/work.h>
#include <pbl/logging/logging.h>
#include <pbl/util/math.h>

#include <pebble/services/audio_companion/dual_mic_test.h>
#include <pebble/services/audio_companion/memory_trial.h>
#include <pebble/services/audio_companion/spool.h>
#include <pebble/services/mic_manager.h>

PBL_LOG_MODULE_DECLARE(service_audio_companion, CONFIG_SERVICE_AUDIO_COMPANION_LOG_LEVEL);

#define CHANNELS         MIC_MANAGER_DUAL_MIC_CHANNELS
#define FRAME_SAMPLES    (AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES * CHANNELS)
#define FRAME_BYTES      (FRAME_SAMPLES * sizeof(int16_t))
#define BYTES_PER_SECOND (MIC_MANAGER_SAMPLE_RATE * CHANNELS * sizeof(int16_t))
#define CLIP_MAX_BYTES   (DUAL_MIC_TEST_MAX_SECONDS * BYTES_PER_SECOND)

#ifndef UNITTEST
_Static_assert(DUAL_MIC_TEST_EXTRAM_OFFSET + CLIP_MAX_BYTES <= AUDIO_COMPANION_EXTRAM_SPOOL_OFFSET,
               "a clip would write over the spool");
#endif

//! How long the microphone may take past the clip's length before it is given up on.
#define RECORD_GRACE_MS (5 * 1000)
//! A clip nobody asks about is erased, and the external RAM given back.
#define KEEP_MS (10 * 60 * 1000)

//! A slice leaves room in the Bluetooth packet pool (24 blocks, of which data may not take the
//! last 8) for the recording's own drain.
#define SEND_PER_SLICE (8U)
#define SEND_PERIOD_MS (100)
//! A link that is full goes to the recording first: its drain comes round every 400 ms.
#define SEND_REFUSED_MS (1000)
//! A window the link will not take is dropped; the receiver asks for what is missing.
#define SEND_GIVE_UP_REFUSALS (40U)

static PBL_MUTEX_DEFINE(s_test_lock);
static AudioCompanionDualMicPhase s_phase;
static bool s_start_pending;
static bool s_finish_pending;
static AudioCompanionDualMicDetail s_detail;
static uint32_t s_clip_id;
static uint32_t s_target_bytes;
static uint32_t s_written_bytes;
static uint32_t s_crc;
static uint64_t s_start_wall_ms;
static int32_t s_gain_mdb;
static struct mic_source_drop_stats s_drops; //!< before the clip while it records, then in it
static int16_t *s_frame;
static bool s_holds_ram;
static uint8_t *s_clip;

static uint32_t s_send_offset;
static uint32_t s_send_end;
static uint32_t s_send_refusals;
static bool s_link_quick;

static void prv_send_timer_cb(struct pbl_work *work);
static void prv_limit_timer_cb(struct pbl_work *work);
static void prv_erase_work_cb(struct pbl_work *work);
static struct pbl_delayed_work s_send_timer = PBL_DELAYED_WORK_INITIALIZER(prv_send_timer_cb);
//! Bounds a recording, then how long its clip is kept.
static struct pbl_delayed_work s_limit_timer = PBL_DELAYED_WORK_INITIALIZER(prv_limit_timer_cb);
//! Not a posted call: the service erases with its lock held, and a post can wait for a free slot.
static struct pbl_delayed_work s_erase_work = PBL_DELAYED_WORK_INITIALIZER(prv_erase_work_cb);

static void prv_set_link_quick(bool quick) {
  if (s_link_quick != quick) {
    s_link_quick = quick;
    audio_companion_set_dual_mic_transfer(quick);
  }
}

static void prv_send_state(void *unused) {
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  const AudioCompanionDualMicStateMsg state = {
    .phase = s_phase,
    .detail = s_detail,
    .channels = CHANNELS,
    .clip_id = s_clip_id,
    .sample_rate_hz = MIC_MANAGER_SAMPLE_RATE,
    .total_bytes = s_written_bytes,
    .crc32 = s_crc,
    .dropped_ms = (s_phase == AudioCompanionDualMicPhaseReady) ? s_drops.dropped_ms : 0,
    .overruns = (s_phase == AudioCompanionDualMicPhaseReady) ? s_drops.xruns : 0,
    .gain_mdb = s_gain_mdb,
    .start_wall_ms = s_start_wall_ms,
  };
  pbl_mutex_unlock(&s_test_lock);
  uint8_t buf[sizeof(state)];
  // Lost if the link has no room: the receiver asks again when it hears nothing.
  (void)pbl_bt_audio_companion_notify_control(
      buf, audio_companion_protocol_build_dual_mic_state(buf, sizeof(buf), &state));
}

//! Forgets the clip. The microphone is already stopped.
static void prv_forget_locked(void) {
  if (s_holds_ram) {
    pbl_ram_put(EXTRAM);
    s_holds_ram = false;
  }
  s_clip = NULL;
  s_phase = AudioCompanionDualMicPhaseNone;
  s_detail = AudioCompanionDualMicDetailComplete;
  s_clip_id = 0;
  s_written_bytes = 0;
  s_crc = 0;
  s_start_wall_ms = 0;
  s_send_offset = 0;
  s_send_end = 0;
}

static void prv_finish(void *unused) {
  mic_manager_release(MicClientDualMicTest); // nothing to do if it was taken from us
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  s_finish_pending = false;
  if (s_phase != AudioCompanionDualMicPhaseRecording) {
    pbl_mutex_unlock(&s_test_lock);
    return;
  }
  // No handler runs any more: the source is stopped
  pbl_free(s_frame);
  s_frame = NULL;
  struct mic_source_drop_stats now;
  mic_source_get_drop_stats(&now);
  // Either one: the clip is for comparing the two
  s_drops.dropped_ms =
      now.dropped_ms - s_drops.dropped_ms + now.second_dropped_ms - s_drops.second_dropped_ms;
  s_drops.xruns = now.xruns - s_drops.xruns;
  if (s_written_bytes > 0) {
    s_phase = AudioCompanionDualMicPhaseReady;
  } else {
    const uint32_t clip_id = s_clip_id;
    prv_forget_locked();
    s_clip_id = clip_id;
    s_phase = AudioCompanionDualMicPhaseFailed;
    s_detail = AudioCompanionDualMicDetailMicUnavailable;
  }
  PBL_LOG_INFO("Dual mic test: %" PRIu32 " bytes, lost %" PRIu32 " ms, %" PRIu32 " overruns",
               s_written_bytes, s_drops.dropped_ms, s_drops.xruns);
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_limit_timer, PBL_MSEC(KEEP_MS));
  pbl_mutex_unlock(&s_test_lock);
  prv_send_state(NULL);
}

static void prv_post_finish_locked(AudioCompanionDualMicDetail detail) {
  if (s_phase == AudioCompanionDualMicPhaseRecording && !s_finish_pending) {
    s_detail = detail;
    // Left to the limit timer if the queue is full
    s_finish_pending = pbl_sys_work_call(prv_finish, NULL);
  }
}

static void prv_frame_handler(int16_t *samples, size_t sample_count, void *context) {
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  if (s_phase == AudioCompanionDualMicPhaseRecording && !s_finish_pending) {
    if (s_written_bytes == 0) {
      s_start_wall_ms = pbl_realtime_ms() - AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS;
    }
    const uint32_t bytes =
        PBL_MIN(sample_count * sizeof(int16_t), (size_t)(s_target_bytes - s_written_bytes));
    s_crc = pbl_crc32(s_crc, samples, bytes);
    memcpy(s_clip + s_written_bytes, samples, bytes);
    s_written_bytes += bytes;
    if (s_written_bytes >= s_target_bytes) {
      prv_post_finish_locked(AudioCompanionDualMicDetailComplete);
    }
  }
  pbl_mutex_unlock(&s_test_lock);
}

//! Dictation took the microphone. What was recorded is kept.
static void prv_preempted(void *context) {
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  prv_post_finish_locked(AudioCompanionDualMicDetailMicTaken);
  pbl_mutex_unlock(&s_test_lock);
}

static bool prv_take_ram_locked(void) {
  if (s_holds_ram) {
    return true;
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  // Each says it is starting before it looks for the other, so they never both go ahead
  if (audio_companion_memory_trial_check_running()) {
    return false;
  }
#endif
  if (pbl_ram_get(EXTRAM) != 0) {
    return false;
  }
  uintptr_t base;
  size_t size;
  pbl_ram_get_region(EXTRAM, &base, &size);
  if (size < (size_t)DUAL_MIC_TEST_EXTRAM_OFFSET + s_target_bytes) {
    pbl_ram_put(EXTRAM);
    return false;
  }
  s_holds_ram = true;
  s_clip = (uint8_t *)(base + DUAL_MIC_TEST_EXTRAM_OFFSET);
  return true;
}

static void prv_start(void *unused) {
  prv_set_link_quick(false);
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  if (!s_start_pending) {
    pbl_mutex_unlock(&s_test_lock); // erased before it began
    return;
  }
  s_start_pending = false;
  struct pbl_audio_caps caps = {0};
  (void)pbl_audio_get_caps(MIC, PBL_AUDIO_CAPTURE, &caps);
  s_gain_mdb = caps.gain_default_mdb;
  mic_source_get_drop_stats(&s_drops);
  s_frame = prv_take_ram_locked() ? pbl_malloc(FRAME_BYTES) : NULL;
  if (s_frame == NULL) {
    const uint32_t clip_id = s_clip_id;
    prv_forget_locked();
    s_clip_id = clip_id;
    s_phase = AudioCompanionDualMicPhaseFailed;
    s_detail = AudioCompanionDualMicDetailNoMemory;
    pbl_mutex_unlock(&s_test_lock);
    prv_send_state(NULL);
    return;
  }
  s_phase = AudioCompanionDualMicPhaseRecording;
  int16_t *const frame = s_frame;
  const uint32_t limit_ms = s_target_bytes / (BYTES_PER_SECOND / 1000U) + RECORD_GRACE_MS;
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_limit_timer, PBL_MSEC(limit_ms));
  pbl_mutex_unlock(&s_test_lock);

  if (!mic_manager_acquire_channels(MicClientDualMicTest, MIC_MANAGER_DUAL_MIC_CHANNELS,
                                    prv_frame_handler, NULL, frame, FRAME_SAMPLES, prv_preempted,
                                    NULL)) {
    prv_finish(NULL); // nothing was recorded, so it ends as failed
    return;
  }
  prv_send_state(NULL);
}

static void prv_erase(void) {
  mic_manager_release(MicClientDualMicTest);
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  s_start_pending = false;
  pbl_free(s_frame);
  s_frame = NULL;
  prv_forget_locked();
  pbl_delayed_work_cancel(&s_limit_timer);
  pbl_mutex_unlock(&s_test_lock);
  prv_set_link_quick(false);
}

static void prv_limit_timer_cb(struct pbl_work *work) {
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  const bool recording = (s_phase == AudioCompanionDualMicPhaseRecording);
  if (recording && !s_finish_pending) {
    s_detail = (s_written_bytes >= s_target_bytes) ? AudioCompanionDualMicDetailComplete
                                                   : AudioCompanionDualMicDetailStalled;
  }
  pbl_mutex_unlock(&s_test_lock);
  if (recording) {
    prv_finish(NULL);
  } else {
    prv_erase();
  }
}

static void prv_erase_work_cb(struct pbl_work *work) {
  prv_erase();
}

static void prv_send_timer_cb(struct pbl_work *work) {
  const uint16_t mtu = pbl_bt_audio_companion_get_effective_mtu();
  uint8_t message[512];
  const size_t header_size = sizeof(AudioCompanionDualMicAudioHeader);
  const size_t room = (mtu > 3U + header_size) ? PBL_MIN((size_t)mtu - 3U, sizeof(message)) : 0;
  bool refused = false;
  bool more = false;

  prv_set_link_quick(true);
  for (uint32_t i = 0; i < SEND_PER_SLICE && !refused; i++) {
    pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
    more = (s_phase == AudioCompanionDualMicPhaseReady) && (s_send_offset < s_send_end);
    size_t length = 0;
    if (more && room > 0) {
      length = PBL_MIN(room - header_size, (size_t)(s_send_end - s_send_offset));
      (void)audio_companion_protocol_build_dual_mic_audio_header(message, header_size, s_clip_id,
                                                                 s_send_offset, (uint16_t)length);
      memcpy(message + header_size, s_clip + s_send_offset, length);
    }
    pbl_mutex_unlock(&s_test_lock);
    if (!more) {
      break;
    }
    refused = (length == 0) || !pbl_bt_audio_companion_notify_data(message, header_size + length);
    pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
    if (refused) {
      if (++s_send_refusals >= SEND_GIVE_UP_REFUSALS) {
        s_send_end = s_send_offset;
      }
    } else {
      s_send_refusals = 0;
      s_send_offset += length;
      if (i == 0) {
        // Still being read, however long one read takes
        pbl_delayed_work_reschedule(&pbl_sys_workq, &s_limit_timer, PBL_MSEC(KEEP_MS));
      }
    }
    more = s_send_offset < s_send_end;
    pbl_mutex_unlock(&s_test_lock);
  }

  if (more) {
    pbl_delayed_work_reschedule(&pbl_sys_workq, &s_send_timer,
                                PBL_MSEC(refused ? SEND_REFUSED_MS : SEND_PERIOD_MS));
  } else {
    prv_set_link_quick(false);
  }
}

uint8_t dual_mic_test_handle_request(const AudioCompanionDualMicTestMsg *msg, bool can_record) {
  uint8_t status = AudioCompanionAckStatusOk;
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  const bool busy = s_start_pending || (s_phase == AudioCompanionDualMicPhaseRecording);
  const bool ours = (msg->clip_id != 0) && (msg->clip_id == s_clip_id);
  switch (msg->operation) {
    case AudioCompanionDualMicOpStart:
      if (busy) {
        status = AudioCompanionAckStatusBadState;
        break;
      }
      if (!can_record || msg->clip_id == 0 || msg->seconds == 0 ||
          msg->seconds > DUAL_MIC_TEST_MAX_SECONDS) {
        status = AudioCompanionAckStatusRejected;
        break;
      }
      if (!pbl_sys_work_call(prv_start, NULL)) {
        status = AudioCompanionAckStatusBusy;
        break;
      }
      pbl_delayed_work_cancel(&s_limit_timer); // it was the last clip's
      prv_forget_locked();
      s_start_pending = true;
      s_clip_id = msg->clip_id;
      s_target_bytes = msg->seconds * BYTES_PER_SECOND;
      break;
    case AudioCompanionDualMicOpStop:
      if (!ours || s_phase != AudioCompanionDualMicPhaseRecording) {
        status = AudioCompanionAckStatusBadState;
        break;
      }
      prv_post_finish_locked(AudioCompanionDualMicDetailStopped);
      break;
    case AudioCompanionDualMicOpQuery:
      if (!pbl_sys_work_call(prv_send_state, NULL)) {
        status = AudioCompanionAckStatusBusy;
      }
      break;
    case AudioCompanionDualMicOpRead:
      if (!ours || s_phase != AudioCompanionDualMicPhaseReady) {
        status = AudioCompanionAckStatusBadState;
        break;
      }
      if (msg->length == 0 || msg->offset >= s_written_bytes) {
        status = AudioCompanionAckStatusRejected;
        break;
      }
      s_send_offset = msg->offset;
      s_send_end = msg->offset + PBL_MIN(msg->length, s_written_bytes - msg->offset);
      s_send_refusals = 0;
      pbl_delayed_work_reschedule(&pbl_sys_workq, &s_send_timer, PBL_NO_WAIT);
      pbl_delayed_work_reschedule(&pbl_sys_workq, &s_limit_timer, PBL_MSEC(KEEP_MS));
      break;
    case AudioCompanionDualMicOpDiscard:
      if (busy) {
        status = AudioCompanionAckStatusBadState;
      } else {
        // At once, so that a start right behind it is not erased too
        pbl_delayed_work_cancel(&s_limit_timer);
        prv_forget_locked();
      }
      break;
    default:
      status = AudioCompanionAckStatusRejected;
      break;
  }
  pbl_mutex_unlock(&s_test_lock);
  return status;
}

bool dual_mic_test_holds_clip(void) {
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  const bool holds = s_start_pending || s_holds_ram;
  pbl_mutex_unlock(&s_test_lock);
  return holds;
}

void dual_mic_test_link_lost(void) {
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  s_send_end = s_send_offset;
  pbl_mutex_unlock(&s_test_lock);
}

void dual_mic_test_erase(void) {
  pbl_mutex_lock(&s_test_lock, PBL_FOREVER);
  const bool any = s_start_pending || s_holds_ram || (s_phase != AudioCompanionDualMicPhaseNone);
  pbl_mutex_unlock(&s_test_lock);
  if (any) {
    pbl_delayed_work_reschedule(&pbl_sys_workq, &s_erase_work, PBL_NO_WAIT);
  }
}

#ifdef UNITTEST
void dual_mic_test_reset(void) {
  prv_erase();
  s_link_quick = false;
  s_finish_pending = false;
}

struct pbl_delayed_work *dual_mic_test_get_send_timer(void) {
  return &s_send_timer;
}
#endif
