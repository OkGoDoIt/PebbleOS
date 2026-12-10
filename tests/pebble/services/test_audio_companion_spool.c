/* SPDX-License-Identifier: Apache-2.0 */

#include "clar.h"
#include "fake_pbl_malloc.h"
#include "pebble/services/audio_companion_private.h"
#include "services/audio_companion/spool.h"
#include "stubs_logging.h"

#include <string.h>

// Spool geometry used below: heap chunks are 4096-byte allocations holding their
// bookkeeping and packed records of (16-byte header + payload). With 50-byte
// payloads each record is 66 bytes, so one heap chunk holds 61 frames (63 before
// the record gained its 2-byte check). External chunks are 32 KB of pure data:
// 496 frames. CONFIG defaults in host tests are min 8192 (2 chunks), max 131072
// (32 chunks), reserve 32768.

#define TEST_PAYLOAD_LEN         (50)
#define RECORD_BYTES             (16 + TEST_PAYLOAD_LEN)
#define FRAMES_PER_CHUNK         (61)
#define SPOOL_FLOOR_BYTES        (8192)
#define SPOOL_CEILING_BYTES      (131072)
#define SPOOL_HEAP_RESERVE_BYTES (32768)
#define MAX_CHUNKS               (32)

#define DATA_HEADER_SIZE (sizeof(AudioCompanionStreamDataHeader))

static uint64_t prv_sample_index(uint32_t seq) {
  return (uint64_t)seq * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES;
}

static void prv_push_one(uint32_t seq) {
  uint8_t payload[TEST_PAYLOAD_LEN];
  memset(payload, (uint8_t)seq, sizeof(payload));
  audio_companion_spool_push(seq, prv_sample_index(seq), payload, sizeof(payload));
}

static void prv_push_range(uint32_t first_seq, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    prv_push_one(first_seq + i);
  }
}

//! Drains one batch (up to max_message_bytes) and returns the frame count.
static uint8_t prv_drain_batch(size_t max_message_bytes, uint32_t *out_first_seq) {
  uint32_t first_seq = 0;
  uint64_t first_sample = 0;
  uint8_t frame_count = 0;
  uint8_t payload[4096];
  size_t payload_len = 0;
  if (!audio_companion_spool_peek_batch(max_message_bytes, DATA_HEADER_SIZE, &first_seq,
                                        &first_sample, &frame_count, payload, sizeof(payload),
                                        &payload_len)) {
    return 0;
  }
  // Validate framing and content of every entry in the batch.
  size_t offset = 0;
  for (uint8_t i = 0; i < frame_count; i++) {
    uint16_t len;
    memcpy(&len, &payload[offset], sizeof(len));
    cl_assert_equal_i(len, TEST_PAYLOAD_LEN);
    offset += sizeof(len);
    cl_assert_equal_i(payload[offset], (uint8_t)(first_seq + i));
    offset += len;
  }
  cl_assert_equal_i(offset, payload_len);
  cl_assert(first_sample == prv_sample_index(first_seq));
  audio_companion_spool_mark_sent_through(first_seq + frame_count - 1);
  if (out_first_seq) {
    *out_first_seq = first_seq;
  }
  return frame_count;
}

void test_audio_companion_spool__initialize(void) {
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  audio_companion_spool_init();
}

void test_audio_companion_spool__cleanup(void) {
  fake_malloc_set_largest_free_block(~(size_t)0);
  audio_companion_spool_deinit();
  fake_pbl_malloc_check_net_allocs();
}

void test_audio_companion_spool__push_then_drain_in_order(void) {
  prv_push_range(0, 10);
  cl_assert_equal_i(audio_companion_spool_frames_pending_send(), 10);

  uint32_t first_seq = 0;
  uint8_t count = prv_drain_batch(1024, &first_seq);
  cl_assert_equal_i(first_seq, 0);
  cl_assert(count > 0 && count <= 10);
  uint8_t total = count;
  while ((count = prv_drain_batch(1024, &first_seq)) > 0) {
    cl_assert_equal_i(first_seq, total);
    total += count;
  }
  cl_assert_equal_i(total, 10);
  cl_assert_equal_i(audio_companion_spool_frames_pending_send(), 0);

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert_equal_i(stats.pushed_frames, 10);
  cl_assert_equal_i(stats.frames_queued, 10); // sent but not yet checkpointed
  cl_assert_equal_i(stats.dropped_overflow_frames, 0);
}

void test_audio_companion_spool__batch_respects_message_size_and_count_caps(void) {
  prv_push_range(0, 64);

  // Room for exactly 3 entries of (2 + 50) bytes after the 20-byte header.
  uint8_t count = prv_drain_batch(DATA_HEADER_SIZE + 3 * (2 + TEST_PAYLOAD_LEN) + 1, NULL);
  cl_assert_equal_i(count, 3);

  // A huge budget is still capped at AUDIO_COMPANION_MAX_FRAMES_PER_DATA_MSG.
  count = prv_drain_batch(1 << 20, NULL);
  cl_assert_equal_i(count, AUDIO_COMPANION_MAX_FRAMES_PER_DATA_MSG);
}

void test_audio_companion_spool__checkpoint_trim_releases_and_drain_survives(void) {
  prv_push_range(0, 100);

  uint32_t first_seq = 0;
  uint8_t count = prv_drain_batch(1 << 20, &first_seq); // sends 0..31
  cl_assert_equal_i(count, 32);

  // Receiver checkpoints through 20; frames 21..31 stay for possible resend.
  audio_companion_spool_trim_through(20);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert_equal_i(stats.frames_queued, 79);

  // Next drain continues at 32 (trim must not disturb the cursor).
  count = prv_drain_batch(1 << 20, &first_seq);
  cl_assert_equal_i(first_seq, 32);
  cl_assert_equal_i(count, 32);
}

void test_audio_companion_spool__rewind_resends_unacked_frames(void) {
  prv_push_range(0, 40);
  uint32_t first_seq = 0;
  cl_assert_equal_i(prv_drain_batch(1 << 20, &first_seq), 32); // 0..31 sent
  audio_companion_spool_trim_through(15);                      // 0..15 persisted

  // Reconnect: everything not checkpointed must be resent, starting at 16.
  audio_companion_spool_rewind_unsent();
  cl_assert_equal_i(audio_companion_spool_frames_pending_send(), 24);
  cl_assert_equal_i(prv_drain_batch(1 << 20, &first_seq), 24);
  cl_assert_equal_i(first_seq, 16);
}

void test_audio_companion_spool__overflow_drops_oldest_and_merges_gap(void) {
  // Cap the spool at its floor: heap has no headroom beyond the reserve.
  audio_companion_spool_test_set_heap_free_bytes(0);

  // Floor is 2 chunks = 122 frames; push 200 so 78+ oldest frames must drop.
  prv_push_range(0, 200);

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert(stats.current_bytes <= SPOOL_FLOOR_BYTES);
  cl_assert(stats.dropped_overflow_frames >= 78);

  AudioCompanionSpoolPendingGap gap;
  cl_assert(audio_companion_spool_take_pending_gap(&gap));
  cl_assert_equal_i(gap.reason, AudioCompanionGapReasonSpoolOverflow);
  cl_assert_equal_i(gap.first_missing_sequence, 0);
  cl_assert(gap.first_missing_sample_index == 0);
  cl_assert_equal_i(gap.missing_frame_count, stats.dropped_overflow_frames);
  cl_assert(!audio_companion_spool_has_pending_gap());

  // The retained window is the *newest* audio ending at sequence 199.
  uint32_t first_seq = 0;
  cl_assert(prv_drain_batch(1 << 20, &first_seq) > 0);
  cl_assert_equal_i(first_seq, gap.first_missing_sequence + gap.missing_frame_count);
  uint8_t count;
  uint32_t last_first = first_seq;
  while ((count = prv_drain_batch(1 << 20, &last_first)) > 0) {
    first_seq = last_first + count;
  }
  cl_assert_equal_i(first_seq, 200);
}

void test_audio_companion_spool__pending_gaps_do_not_merge_different_reasons(void) {
  audio_companion_spool_record_gap(10, 5, prv_sample_index(10),
                                   AudioCompanionGapReasonSilenceSuppressed);
  audio_companion_spool_record_gap(15, 2, prv_sample_index(15), AudioCompanionGapReasonMicConflict);

  AudioCompanionSpoolPendingGap gap;
  cl_assert(audio_companion_spool_take_pending_gap(&gap));
  cl_assert_equal_i(gap.reason, AudioCompanionGapReasonSilenceSuppressed);
  cl_assert_equal_i(gap.first_missing_sequence, 10);
  cl_assert_equal_i(gap.missing_frame_count, 5);

  cl_assert(audio_companion_spool_take_pending_gap(&gap));
  cl_assert_equal_i(gap.reason, AudioCompanionGapReasonMicConflict);
  cl_assert_equal_i(gap.first_missing_sequence, 15);
  cl_assert_equal_i(gap.missing_frame_count, 2);

  cl_assert(!audio_companion_spool_has_pending_gap());
}

void test_audio_companion_spool__trims_optional_chunks_under_heap_pressure(void) {
  // Plenty of heap: the spool may grow past the floor toward the ceiling.
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  prv_push_range(0, FRAMES_PER_CHUNK * 4);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert(stats.current_bytes > SPOOL_FLOOR_BYTES);
  cl_assert_equal_i(stats.dropped_overflow_frames, 0);

  // Heap pressure: the next spool touch releases optional chunks back to the
  // floor before accepting new audio.
  audio_companion_spool_test_set_heap_free_bytes(SPOOL_HEAP_RESERVE_BYTES - 1);
  prv_push_range(FRAMES_PER_CHUNK * 4, FRAMES_PER_CHUNK * 2);
  audio_companion_spool_get_stats(&stats);
  cl_assert(stats.current_bytes <= SPOOL_FLOOR_BYTES);
  cl_assert(stats.dropped_overflow_frames > 0);
  cl_assert(audio_companion_spool_has_pending_gap());
}

void test_audio_companion_spool__pressure_policy_can_trim_without_push(void) {
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  prv_push_range(0, FRAMES_PER_CHUNK * 5);

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert(stats.current_bytes > SPOOL_FLOOR_BYTES);

  audio_companion_spool_test_set_heap_free_bytes(SPOOL_HEAP_RESERVE_BYTES - 1);
  audio_companion_spool_apply_pressure_policy();

  audio_companion_spool_get_stats(&stats);
  cl_assert(stats.current_bytes <= SPOOL_FLOOR_BYTES);
  cl_assert(stats.dropped_overflow_frames > 0);
  cl_assert(audio_companion_spool_has_pending_gap());
}

void test_audio_companion_spool__never_exceeds_ceiling(void) {
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  prv_push_range(0, FRAMES_PER_CHUNK * (MAX_CHUNKS + 4));
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert(stats.current_bytes <= SPOOL_CEILING_BYTES);
  cl_assert(stats.high_water_bytes <= SPOOL_CEILING_BYTES);
  cl_assert(stats.dropped_overflow_frames > 0);
}

void test_audio_companion_spool__trim_frees_emptied_chunks(void) {
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  prv_push_range(0, FRAMES_PER_CHUNK * 3);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  const uint32_t grown_bytes = stats.current_bytes;
  cl_assert(grown_bytes >= 3 * 4096);

  // Drain and checkpoint everything: chunks must be returned to the heap.
  uint32_t first_seq = 0;
  while (prv_drain_batch(1 << 20, &first_seq) > 0) {
  }
  audio_companion_spool_trim_through(FRAMES_PER_CHUNK * 3 - 1);
  audio_companion_spool_get_stats(&stats);
  cl_assert_equal_i(stats.frames_queued, 0);
  cl_assert(stats.current_bytes < grown_bytes);

  // The spool must still accept and deliver new frames afterwards.
  prv_push_range(1000, 5);
  cl_assert_equal_i(prv_drain_batch(1 << 20, &first_seq), 5);
  cl_assert_equal_i(first_seq, 1000);
}

void test_audio_companion_spool__explicit_gap_records_merge(void) {
  audio_companion_spool_record_gap(10, 5, prv_sample_index(10), AudioCompanionGapReasonMicConflict);
  // A contiguous same-reason gap merges into the pending record (different reasons stay separate,
  // see pending_gaps_do_not_merge_different_reasons).
  audio_companion_spool_record_gap(15, 3, prv_sample_index(15), AudioCompanionGapReasonMicConflict);

  AudioCompanionSpoolPendingGap gap;
  cl_assert(audio_companion_spool_take_pending_gap(&gap));
  cl_assert_equal_i(gap.first_missing_sequence, 10);
  cl_assert_equal_i(gap.missing_frame_count, 8);
  cl_assert_equal_i(gap.reason, AudioCompanionGapReasonMicConflict);

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert_equal_i(stats.gap_records, 1);
}

//! A ring fill whose sequence space has holes (a pause or suppressed silence consumed sequence
//! numbers without pushing frames) must report one record per contiguous run of lost frames,
//! never one span stretched across the hole.
void test_audio_companion_spool__overflow_gap_splits_at_sequence_holes(void) {
  audio_companion_spool_test_set_heap_free_bytes(0); // pin the spool at its 2-chunk floor

  // Three runs separated by 1000-sequence holes, 100 frames each. Only the newest ~122 frames
  // survive, so the first run and part of the second are dropped by the ring.
  for (uint32_t run = 0; run < 3; run++) {
    prv_push_range(run * 1000, 100);
  }

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert(stats.dropped_overflow_frames > 0);
  cl_assert_equal_i(stats.gap_coalesced_frames, 0);

  // Every reported range must lie inside a run that was actually pushed, and the reported frames
  // must add up to exactly what the ring dropped.
  uint32_t reported = 0;
  AudioCompanionSpoolPendingGap gap;
  uint32_t previous_end = 0;
  while (audio_companion_spool_take_pending_gap(&gap)) {
    cl_assert_equal_i(gap.reason, AudioCompanionGapReasonSpoolOverflow);
    cl_assert(gap.missing_frame_count > 0);
    const uint32_t run = gap.first_missing_sequence / 1000;
    const uint32_t offset_in_run = gap.first_missing_sequence % 1000;
    cl_assert(run < 3);
    // The whole claimed range stays within the 100 frames that run actually contained.
    cl_assert(offset_in_run + gap.missing_frame_count <= 100);
    cl_assert(gap.first_missing_sample_index == prv_sample_index(gap.first_missing_sequence));
    cl_assert(gap.first_missing_sequence >= previous_end); // sorted, non-overlapping
    previous_end = gap.first_missing_sequence + gap.missing_frame_count;
    reported += gap.missing_frame_count;
  }
  cl_assert_equal_i(reported, stats.dropped_overflow_frames);
}

//! Loss that arrives while the pending table is full must keep its own range instead of being
//! added to whatever record happens to be newest.
void test_audio_companion_spool__full_gap_table_keeps_ranges_truthful(void) {
  // Every slot holds a distinct reason-and-range, none abutting: fill the table.
  const uint8_t reasons[] = {
    AudioCompanionGapReasonMicConflict,    AudioCompanionGapReasonUserDisabled,
    AudioCompanionGapReasonLowBattery,     AudioCompanionGapReasonCodecError,
    AudioCompanionGapReasonTransportReset, AudioCompanionGapReasonPowerSave,
  };
  for (uint32_t i = 0; i < AUDIO_COMPANION_MAX_PENDING_GAPS; i++) {
    const uint32_t start = 100 + i * 100;
    audio_companion_spool_record_gap(start, 5, prv_sample_index(start), reasons[i % 6]);
  }

  // One more, far away from everything already queued.
  audio_companion_spool_record_gap(90000, 7, prv_sample_index(90000),
                                   AudioCompanionGapReasonSpoolOverflow);

  bool found_new = false;
  uint32_t previous_end = 0;
  AudioCompanionSpoolPendingGap gap;
  while (audio_companion_spool_take_pending_gap(&gap)) {
    cl_assert(gap.first_missing_sequence >= previous_end);
    previous_end = gap.first_missing_sequence + gap.missing_frame_count;
    if (gap.reason != AudioCompanionGapReasonSpoolOverflow) {
      // No pre-existing record may be stretched over the new loss at 90000.
      cl_assert(previous_end <= 90000);
      continue;
    }
    // The new loss kept its own range exactly.
    cl_assert_equal_i(gap.first_missing_sequence, 90000);
    cl_assert_equal_i(gap.missing_frame_count, 7);
    found_new = true;
  }
  cl_assert(found_new);

  // The fold that freed the slot is accounted, not silent.
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert(stats.gap_coalesced_frames > 0);
}

//! Suppressed silence must never absorb genuine loss: the phone renders silence as "quiet" and
//! hides it from the coverage timeline, so a fold in that direction would erase real loss.
void test_audio_companion_spool__fold_never_reports_loss_as_silence(void) {
  for (uint32_t i = 0; i < AUDIO_COMPANION_MAX_PENDING_GAPS; i++) {
    const uint32_t start = 100 + i * 100;
    // The newest slot holds a silence record: that is the one the old code dumped onto.
    audio_companion_spool_record_gap(start, 5, prv_sample_index(start),
                                     (i % 2 == 1) ? AudioCompanionGapReasonSilenceSuppressed
                                                  : AudioCompanionGapReasonSpoolOverflow);
  }
  audio_companion_spool_record_gap(90000, 7, prv_sample_index(90000),
                                   AudioCompanionGapReasonMicConflict);

  // Sum the frames each reason claims. Folding may widen a loss record over a silence record,
  // but never the reverse, so the silence total can only shrink.
  uint32_t silence_frames = 0;
  AudioCompanionSpoolPendingGap gap;
  while (audio_companion_spool_take_pending_gap(&gap)) {
    if (gap.reason == AudioCompanionGapReasonSilenceSuppressed) {
      silence_frames += gap.missing_frame_count;
    }
  }
  cl_assert(silence_frames <= (AUDIO_COMPANION_MAX_PENDING_GAPS / 2) * 5);
}

//! Records that abut each other merge exactly, regardless of which slot holds the neighbour and
//! which side the new loss lands on.
void test_audio_companion_spool__exact_merge_finds_any_slot_either_direction(void) {
  audio_companion_spool_record_gap(100, 5, prv_sample_index(100),
                                   AudioCompanionGapReasonMicConflict);
  audio_companion_spool_record_gap(500, 5, prv_sample_index(500),
                                   AudioCompanionGapReasonSilenceSuppressed);
  // Abuts the *older* record, not the newest one.
  audio_companion_spool_record_gap(105, 3, prv_sample_index(105),
                                   AudioCompanionGapReasonMicConflict);
  // Abuts the silence record from below.
  audio_companion_spool_record_gap(495, 5, prv_sample_index(495),
                                   AudioCompanionGapReasonSilenceSuppressed);

  AudioCompanionSpoolPendingGap gap;
  cl_assert(audio_companion_spool_take_pending_gap(&gap));
  cl_assert_equal_i(gap.reason, AudioCompanionGapReasonMicConflict);
  cl_assert_equal_i(gap.first_missing_sequence, 100);
  cl_assert_equal_i(gap.missing_frame_count, 8);

  cl_assert(audio_companion_spool_take_pending_gap(&gap));
  cl_assert_equal_i(gap.reason, AudioCompanionGapReasonSilenceSuppressed);
  cl_assert_equal_i(gap.first_missing_sequence, 495);
  cl_assert_equal_i(gap.missing_frame_count, 10);
  cl_assert(gap.first_missing_sample_index == prv_sample_index(495));

  cl_assert(!audio_companion_spool_has_pending_gap());
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert_equal_i(stats.gap_coalesced_frames, 0);
}

void test_audio_companion_spool__variable_length_payloads_roundtrip(void) {
  // Mix of sizes incl. the maximum; validates packed record framing.
  const uint16_t lengths[] = {1, 25, 100, AUDIO_COMPANION_MAX_ENCODED_FRAME_BYTES, 7};
  uint8_t payload[AUDIO_COMPANION_MAX_ENCODED_FRAME_BYTES];
  for (uint32_t i = 0; i < 5; i++) {
    memset(payload, (uint8_t)(0xA0 + i), lengths[i]);
    audio_companion_spool_push(i, prv_sample_index(i), payload, lengths[i]);
  }

  uint32_t first_seq = 0;
  uint64_t first_sample = 0;
  uint8_t frame_count = 0;
  uint8_t buf[2048];
  size_t buf_len = 0;
  cl_assert(audio_companion_spool_peek_batch(1 << 20, DATA_HEADER_SIZE, &first_seq, &first_sample,
                                             &frame_count, buf, sizeof(buf), &buf_len));
  cl_assert_equal_i(frame_count, 5);
  size_t offset = 0;
  for (uint32_t i = 0; i < 5; i++) {
    uint16_t len;
    memcpy(&len, &buf[offset], sizeof(len));
    cl_assert_equal_i(len, lengths[i]);
    offset += sizeof(len);
    cl_assert_equal_i(buf[offset], 0xA0 + i);
    cl_assert_equal_i(buf[offset + len - 1], 0xA0 + i);
    offset += len;
  }
  cl_assert_equal_i(offset, buf_len);
}

void test_audio_companion_spool__reset_clears_everything(void) {
  prv_push_range(0, 100);
  audio_companion_spool_record_gap(5, 2, 0, AudioCompanionGapReasonMicConflict);
  audio_companion_spool_reset();

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert_equal_i(stats.pushed_frames, 0);
  cl_assert_equal_i(stats.frames_queued, 0);
  cl_assert_equal_i(stats.current_bytes, 0);
  cl_assert(!audio_companion_spool_has_pending_gap());
  cl_assert_equal_i(audio_companion_spool_frames_pending_send(), 0);
}

// Recycling a chunk is not loss when the drain already sent everything in it. In steady state
// the spool sits at its floor with the head chunk full of frames the receiver holds and has
// simply not checkpoint-trimmed yet; reporting those as an overflow gap told the phone it had
// lost audio it was storing -- ~30 frames every 300 on 2026-09-09, 10% of the day drawn as
// missing while every sequence number was on disk.
void test_audio_companion_spool__recycling_sent_frames_records_no_gap(void) {
  audio_companion_spool_test_set_heap_free_bytes(0); // pin the spool at its 2-chunk floor
  prv_push_range(0, FRAMES_PER_CHUNK * 2);

  // The receiver took all of it (sent, not yet trimmed by a checkpoint).
  uint32_t first_seq = 0;
  while (prv_drain_batch(1 << 20, &first_seq) > 0) {
  }
  cl_assert_equal_i(audio_companion_spool_frames_pending_send(), 0);

  // More audio recycles the head chunk: delivered frames, so no gap and no drop.
  prv_push_range(FRAMES_PER_CHUNK * 2, FRAMES_PER_CHUNK);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert_equal_i(stats.dropped_overflow_frames, 0);
  cl_assert(!audio_companion_spool_has_pending_gap());

  // The new frames drain in order, straight after what was already sent.
  cl_assert(prv_drain_batch(1 << 20, &first_seq) > 0);
  cl_assert_equal_i(first_seq, FRAMES_PER_CHUNK * 2);
}

// ...and when the recycled chunk is only partly sent, the gap names exactly the unsent tail.
void test_audio_companion_spool__recycling_reports_only_the_unsent_tail(void) {
  audio_companion_spool_test_set_heap_free_bytes(0);
  prv_push_range(0, FRAMES_PER_CHUNK * 2);

  // Send some, but not all, of the head chunk: small messages so the cursor stops inside it.
  const size_t small_message = DATA_HEADER_SIZE + 4 * (sizeof(uint16_t) + TEST_PAYLOAD_LEN);
  uint32_t sent = 0;
  uint32_t first_seq = 0;
  while (sent < FRAMES_PER_CHUNK / 2) {
    const uint8_t count = prv_drain_batch(small_message, &first_seq);
    cl_assert(count > 0);
    sent += count;
  }
  cl_assert(sent < FRAMES_PER_CHUNK);

  prv_push_range(FRAMES_PER_CHUNK * 2, FRAMES_PER_CHUNK);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  cl_assert_equal_i(stats.dropped_overflow_frames, FRAMES_PER_CHUNK - sent);

  AudioCompanionSpoolPendingGap gap;
  cl_assert(audio_companion_spool_take_pending_gap(&gap));
  cl_assert_equal_i(gap.reason, AudioCompanionGapReasonSpoolOverflow);
  cl_assert_equal_i(gap.first_missing_sequence, sent);
  cl_assert_equal_i(gap.missing_frame_count, FRAMES_PER_CHUNK - sent);
  cl_assert(gap.first_missing_sample_index == prv_sample_index(sent));
  cl_assert(!audio_companion_spool_has_pending_gap());

  // The drain resumes at the first surviving frame: the start of the second chunk.
  cl_assert(prv_drain_batch(1 << 20, &first_seq) > 0);
  cl_assert_equal_i(first_seq, FRAMES_PER_CHUNK);
}

// ---------------------------------------------------------------------------------------------
// External backing

#define EXT_CHUNK_BYTES      AUDIO_COMPANION_SPOOL_EXTERNAL_CHUNK_BYTES
#define EXT_SLOTS            (8)
#define EXT_FRAMES_PER_CHUNK (EXT_CHUNK_BYTES / RECORD_BYTES) // 496
#define EXT_CAPACITY_FRAMES  (EXT_SLOTS * EXT_FRAMES_PER_CHUNK)
#define RECORD_SEQUENCE_AT   (0)
#define RECORD_LENGTH_AT     (12)
#define RECORD_PAYLOAD_AT    (16)

static uint8_t s_region[EXT_SLOTS * EXT_CHUNK_BYTES];
static uint32_t s_delivered[8192];

static void prv_attach(void) {
  cl_assert(audio_companion_spool_set_external_region(s_region, sizeof(s_region)));
  cl_assert(audio_companion_spool_uses_external_region());
}

//! Record k of external slot `slot` (slots fill in order from 0; every record is RECORD_BYTES).
static uint8_t *prv_ext_record(uint32_t slot, uint32_t k) {
  return &s_region[slot * EXT_CHUNK_BYTES + k * RECORD_BYTES];
}

static uint8_t *prv_heap_record(uint32_t chunk, uint32_t k) {
  uint8_t *data = audio_companion_spool_test_chunk_data(chunk);
  cl_assert(data != NULL);
  return data + k * RECORD_BYTES;
}

static void prv_flip_payload(uint8_t *record) {
  record[RECORD_PAYLOAD_AT + 5] ^= 0xff;
}

static void prv_corrupt_length(uint8_t *record) {
  const uint16_t huge = 0xffff;
  memcpy(&record[RECORD_LENGTH_AT], &huge, sizeof(huge));
}

//! Drains everything (marking it sent) into s_delivered; batches never cross a sequence hole.
static uint32_t prv_drain_all(void) {
  uint32_t n = 0;
  uint32_t first_seq = 0;
  uint8_t count;
  while ((count = prv_drain_batch(1 << 20, &first_seq)) > 0) {
    for (uint8_t i = 0; i < count; i++) {
      cl_assert(n < (sizeof(s_delivered) / sizeof(s_delivered[0])));
      s_delivered[n++] = first_seq + i;
    }
  }
  return n;
}

static void prv_assert_delivered(uint32_t at, uint32_t first_seq, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    cl_assert_equal_i(s_delivered[at + i], first_seq + i);
  }
}

static void prv_assert_gap(uint32_t first_seq, uint32_t count) {
  AudioCompanionSpoolPendingGap gap;
  cl_assert(audio_companion_spool_take_pending_gap(&gap));
  cl_assert_equal_i(gap.reason, AudioCompanionGapReasonSpoolOverflow);
  cl_assert_equal_i(gap.first_missing_sequence, first_seq);
  cl_assert_equal_i(gap.missing_frame_count, count);
  cl_assert(gap.first_missing_sample_index == prv_sample_index(first_seq));
}

static AudioCompanionSpoolStats prv_stats(void) {
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  return stats;
}

void test_audio_companion_spool__external_attach_and_detach_rules(void) {
  cl_assert(!audio_companion_spool_uses_external_region());
  cl_assert(!prv_stats().external);
  cl_assert_equal_i(prv_stats().capacity_bytes, SPOOL_CEILING_BYTES);

  // Not while frames are queued, in either direction.
  prv_push_one(0);
  cl_assert(!audio_companion_spool_set_external_region(s_region, sizeof(s_region)));
  cl_assert(!audio_companion_spool_uses_external_region());

  // Sent and checkpointed: the heap keeps an empty tail chunk, which the switch releases.
  prv_drain_all();
  audio_companion_spool_trim_through(0);
  audio_companion_spool_record_gap(50, 2, prv_sample_index(50), AudioCompanionGapReasonMicConflict);
  const AudioCompanionSpoolStats before = prv_stats();
  cl_assert_equal_i(before.frames_queued, 0);
  cl_assert(before.current_bytes > 0);

  // Too small: two whole external chunks are needed.
  cl_assert(!audio_companion_spool_set_external_region(s_region, 2 * EXT_CHUNK_BYTES - 1));
  cl_assert(!audio_companion_spool_uses_external_region());

  prv_attach();
  AudioCompanionSpoolStats after = prv_stats();
  cl_assert(after.external);
  cl_assert_equal_i(after.capacity_bytes, sizeof(s_region));
  cl_assert_equal_i(after.current_bytes, 0);
  // Counters and pending gaps survive the switch.
  cl_assert_equal_i(after.pushed_frames, before.pushed_frames);
  cl_assert_equal_i(after.gap_records, before.gap_records);
  cl_assert_equal_i(after.high_water_bytes, before.high_water_bytes);
  cl_assert(audio_companion_spool_has_pending_gap());

  prv_push_one(1);
  cl_assert(!audio_companion_spool_set_external_region(NULL, 0));
  cl_assert(audio_companion_spool_uses_external_region());
  prv_drain_all();
  audio_companion_spool_trim_through(1);
  cl_assert(audio_companion_spool_set_external_region(NULL, 0));
  cl_assert(!audio_companion_spool_uses_external_region());
  cl_assert_equal_i(prv_stats().pushed_frames, 2);
  cl_assert(audio_companion_spool_has_pending_gap());

  // The bookkeeping allocation can fail: stay on the heap.
  fake_malloc_set_largest_free_block(16);
  cl_assert(!audio_companion_spool_set_external_region(s_region, sizeof(s_region)));
  cl_assert(!audio_companion_spool_uses_external_region());
  fake_malloc_set_largest_free_block(~(size_t)0);

  // Still works on the heap afterwards.
  prv_push_range(10, 3);
  cl_assert_equal_i(prv_drain_all(), 3);
}

void test_audio_companion_spool__external_holds_more_than_heap_and_ignores_pressure(void) {
  audio_companion_spool_test_set_heap_free_bytes(0); // the heap backing would sit at its floor
  prv_attach();
  prv_push_range(0, EXT_CAPACITY_FRAMES);

  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.dropped_overflow_frames, 0);
  cl_assert_equal_i(stats.frames_queued, EXT_CAPACITY_FRAMES);
  cl_assert_equal_i(stats.current_bytes, sizeof(s_region));
  cl_assert(stats.current_bytes > SPOOL_CEILING_BYTES);
  cl_assert_equal_i(stats.high_water_bytes, sizeof(s_region));

  audio_companion_spool_apply_pressure_policy();
  stats = prv_stats();
  cl_assert_equal_i(stats.frames_queued, EXT_CAPACITY_FRAMES);
  cl_assert(!audio_companion_spool_has_pending_gap());

  cl_assert_equal_i(prv_drain_all(), EXT_CAPACITY_FRAMES);
  prv_assert_delivered(0, 0, EXT_CAPACITY_FRAMES);
}

void test_audio_companion_spool__external_full_drops_oldest_unsent_as_gap(void) {
  prv_attach();
  prv_push_range(0, EXT_CAPACITY_FRAMES + 10);

  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK);
  cl_assert_equal_i(stats.frames_queued, EXT_CAPACITY_FRAMES + 10 - EXT_FRAMES_PER_CHUNK);
  cl_assert_equal_i(stats.frames_pending_send, stats.frames_queued);
  cl_assert_equal_i(stats.current_bytes, sizeof(s_region));
  prv_assert_gap(0, EXT_FRAMES_PER_CHUNK);
  cl_assert(!audio_companion_spool_has_pending_gap());

  const uint32_t n = prv_drain_all();
  cl_assert_equal_i(n, stats.frames_queued);
  prv_assert_delivered(0, EXT_FRAMES_PER_CHUNK, n);
}

void test_audio_companion_spool__external_full_drops_sent_frames_silently(void) {
  prv_attach();
  prv_push_range(0, EXT_CAPACITY_FRAMES);

  // Partly sent head chunk: the unsent tail of it is the gap.
  for (int i = 0; i < 4; i++) {
    cl_assert_equal_i(prv_drain_batch(1 << 20, NULL), 32); // 0..127 sent
  }
  prv_push_one(EXT_CAPACITY_FRAMES);
  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK - 128);
  cl_assert_equal_i(stats.frames_queued, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK + 1);
  cl_assert_equal_i(stats.frames_pending_send, stats.frames_queued);
  prv_assert_gap(128, EXT_FRAMES_PER_CHUNK - 128);
  cl_assert(!audio_companion_spool_has_pending_gap());

  // Head chunk fully sent (and some of the next): recycling it is no loss.
  const uint32_t batches = EXT_FRAMES_PER_CHUNK / 32 + 1;
  for (uint32_t i = 0; i < batches; i++) {
    cl_assert_equal_i(prv_drain_batch(1 << 20, NULL), 32);
  }
  const uint32_t sent_through = EXT_FRAMES_PER_CHUNK + 32 * batches - 1;
  const uint32_t sent_of_next = sent_through + 1 - 2 * EXT_FRAMES_PER_CHUNK;
  // Fill the recycled tail (it holds one frame), then one more recycles the head.
  prv_push_range(EXT_CAPACITY_FRAMES + 1, EXT_FRAMES_PER_CHUNK);
  stats = prv_stats();
  cl_assert_equal_i(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK - 128);
  cl_assert(!audio_companion_spool_has_pending_gap());
  cl_assert_equal_i(stats.frames_queued, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK + 1);
  cl_assert_equal_i(stats.frames_pending_send, stats.frames_queued - sent_of_next);

  const uint32_t n = prv_drain_all();
  cl_assert_equal_i(n, stats.frames_pending_send);
  prv_assert_delivered(0, sent_through + 1, n);
}

void test_audio_companion_spool__external_trim_rewind_and_batches_across_chunks(void) {
  prv_attach();
  const uint32_t total = 4 * EXT_FRAMES_PER_CHUNK + 8; // five chunks
  prv_push_range(0, total);

  // Past the first two chunks.
  const uint32_t batches = 2 * EXT_FRAMES_PER_CHUNK / 32 + 4;
  uint32_t first_seq = 0;
  for (uint32_t i = 0; i < batches; i++) {
    cl_assert_equal_i(prv_drain_batch(1 << 20, &first_seq), 32);
    cl_assert_equal_i(first_seq, i * 32); // contiguous across chunk boundaries
  }

  const uint32_t trim = 2 * EXT_FRAMES_PER_CHUNK + 4;
  const uint32_t kept = total - 1 - trim;
  audio_companion_spool_trim_through(trim);
  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.frames_queued, kept);
  cl_assert_equal_i(stats.frames_pending_send, total - 32 * batches);
  cl_assert_equal_i(stats.current_bytes, 3 * EXT_CHUNK_BYTES); // two emptied chunks released

  audio_companion_spool_rewind_unsent();
  cl_assert_equal_i(audio_companion_spool_frames_pending_send(), kept);
  cl_assert_equal_i(prv_drain_all(), kept);
  prv_assert_delivered(0, trim + 1, kept);

  // Fully checkpointed: chunks go back to the region and are reused.
  audio_companion_spool_trim_through(total - 1);
  cl_assert_equal_i(prv_stats().frames_queued, 0);
  prv_push_range(2 * total, EXT_CAPACITY_FRAMES);
  stats = prv_stats();
  cl_assert_equal_i(stats.dropped_overflow_frames, 0);
  cl_assert_equal_i(prv_drain_all(), EXT_CAPACITY_FRAMES);
  prv_assert_delivered(0, 2 * total, EXT_CAPACITY_FRAMES);
}

void test_audio_companion_spool__external_reset_keeps_region(void) {
  prv_attach();
  prv_push_range(0, 1000);
  audio_companion_spool_reset();

  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert(stats.external);
  cl_assert_equal_i(stats.frames_queued, 0);
  cl_assert_equal_i(stats.current_bytes, 0);
  cl_assert_equal_i(stats.pushed_frames, 0);

  prv_push_range(5000, EXT_CAPACITY_FRAMES);
  cl_assert_equal_i(prv_stats().dropped_overflow_frames, 0);
  cl_assert_equal_i(prv_drain_all(), EXT_CAPACITY_FRAMES);
  prv_assert_delivered(0, 5000, EXT_CAPACITY_FRAMES);
}

//! Runs of 100 frames 1000 sequences apart: runs straddle chunk boundaries, chunks hold several
//! runs, and the ring overflows.
void test_audio_companion_spool__external_sequence_holes_within_and_across_chunks(void) {
  prv_attach();
  const uint32_t runs = 50;
  for (uint32_t run = 0; run < runs; run++) {
    prv_push_range(run * 1000, 100);
  }
  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert(stats.dropped_overflow_frames > 0);
  cl_assert_equal_i(stats.dropped_overflow_frames + stats.frames_queued, runs * 100);

  uint32_t reported = 0;
  uint32_t previous_end = 0;
  AudioCompanionSpoolPendingGap gap;
  while (audio_companion_spool_take_pending_gap(&gap)) {
    cl_assert_equal_i(gap.reason, AudioCompanionGapReasonSpoolOverflow);
    cl_assert(gap.first_missing_sequence % 1000 + gap.missing_frame_count <= 100);
    cl_assert(gap.first_missing_sequence >= previous_end);
    cl_assert(gap.first_missing_sample_index == prv_sample_index(gap.first_missing_sequence));
    previous_end = gap.first_missing_sequence + gap.missing_frame_count;
    reported += gap.missing_frame_count;
  }
  cl_assert_equal_i(reported, stats.dropped_overflow_frames);

  // Batches never cross a hole, and everything retained arrives.
  uint32_t delivered = 0;
  uint32_t first_seq = 0;
  uint8_t count;
  while ((count = prv_drain_batch(1 << 20, &first_seq)) > 0) {
    cl_assert_equal_i(first_seq / 1000, (first_seq + count - 1) / 1000);
    delivered += count;
  }
  cl_assert_equal_i(delivered, stats.frames_queued);
}

// ---------------------------------------------------------------------------------------------
// Corruption

void test_audio_companion_spool__external_corrupt_payload_while_sending(void) {
  prv_attach();
  prv_push_range(0, 3 * EXT_FRAMES_PER_CHUNK); // chunks 0..2, chunk 2 is the tail

  // The drain cursor is mid-chunk when the bad record is reached.
  const size_t five = DATA_HEADER_SIZE + 5 * (sizeof(uint16_t) + TEST_PAYLOAD_LEN);
  cl_assert_equal_i(prv_drain_batch(five, NULL), 5);
  prv_flip_payload(prv_ext_record(0, 10));
  prv_flip_payload(prv_ext_record(2, 100));

  const uint32_t n = prv_drain_all();
  cl_assert_equal_i(n, 5 + EXT_FRAMES_PER_CHUNK + 100);
  prv_assert_delivered(0, 5, 5);
  prv_assert_delivered(5, EXT_FRAMES_PER_CHUNK, EXT_FRAMES_PER_CHUNK + 100);

  prv_assert_gap(10, EXT_FRAMES_PER_CHUNK - 10);
  prv_assert_gap(2 * EXT_FRAMES_PER_CHUNK + 100, EXT_FRAMES_PER_CHUNK - 100);
  cl_assert(!audio_companion_spool_has_pending_gap());

  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.check_failures, 2);
  cl_assert_equal_i(stats.dropped_overflow_frames, 2 * EXT_FRAMES_PER_CHUNK - 110);
  cl_assert_equal_i(stats.frames_queued, 3 * EXT_FRAMES_PER_CHUNK - stats.dropped_overflow_frames);
  cl_assert_equal_i(stats.frames_pending_send, 0);

  // The truncated tail takes new frames and they deliver.
  const uint32_t next = 4 * EXT_FRAMES_PER_CHUNK;
  prv_push_range(next, 50);
  cl_assert_equal_i(prv_drain_all(), 50);
  prv_assert_delivered(0, next, 50);
  audio_companion_spool_trim_through(next + 49);
  cl_assert_equal_i(prv_stats().frames_queued, 0);
}

void test_audio_companion_spool__external_corrupt_length_of_first_record_while_sending(void) {
  prv_attach();
  prv_push_range(0, 3 * EXT_FRAMES_PER_CHUNK);
  prv_corrupt_length(prv_ext_record(1, 0));

  const uint32_t n = prv_drain_all();
  cl_assert_equal_i(n, 2 * EXT_FRAMES_PER_CHUNK);
  prv_assert_delivered(0, 0, EXT_FRAMES_PER_CHUNK);
  prv_assert_delivered(EXT_FRAMES_PER_CHUNK, 2 * EXT_FRAMES_PER_CHUNK, EXT_FRAMES_PER_CHUNK);
  prv_assert_gap(EXT_FRAMES_PER_CHUNK, EXT_FRAMES_PER_CHUNK);
  cl_assert(!audio_companion_spool_has_pending_gap());

  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.check_failures, 1);
  cl_assert_equal_i(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK);
  cl_assert_equal_i(stats.frames_queued, 2 * EXT_FRAMES_PER_CHUNK);
  cl_assert_equal_i(stats.frames_pending_send, 0);
}

void test_audio_companion_spool__external_corrupt_first_record_of_recycled_chunk(void) {
  prv_attach();
  prv_push_range(0, EXT_CAPACITY_FRAMES);
  prv_flip_payload(prv_ext_record(0, 0));

  prv_push_one(EXT_CAPACITY_FRAMES); // recycles chunk 0
  prv_assert_gap(0, EXT_FRAMES_PER_CHUNK);
  cl_assert(!audio_companion_spool_has_pending_gap());
  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.check_failures, 1);
  cl_assert_equal_i(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK);
  cl_assert_equal_i(stats.frames_queued, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK + 1);
  cl_assert_equal_i(stats.frames_pending_send, stats.frames_queued);

  cl_assert_equal_i(prv_drain_all(), stats.frames_queued);
  prv_assert_delivered(0, EXT_FRAMES_PER_CHUNK, stats.frames_queued);
}

//! A bad record in the middle of a recycled chunk makes the rest of it one gap through the
//! chunk's last sequence, holes included, instead of the per-run gaps a clean walk reports.
void test_audio_companion_spool__external_corrupt_middle_record_of_recycled_chunk(void) {
  prv_attach();
  prv_push_range(0, 100);
  prv_push_range(1000, EXT_FRAMES_PER_CHUNK - 100);
  const uint32_t chunk_0_last = 1000 + EXT_FRAMES_PER_CHUNK - 100 - 1;
  prv_push_range(2000, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK);
  const size_t ten = DATA_HEADER_SIZE + 10 * (sizeof(uint16_t) + TEST_PAYLOAD_LEN);
  cl_assert_equal_i(prv_drain_batch(ten, NULL), 10); // 0..9 sent
  prv_corrupt_length(prv_ext_record(0, 50));

  prv_push_one(9000); // recycles chunk 0
  prv_assert_gap(10, chunk_0_last - 10 + 1);
  cl_assert(!audio_companion_spool_has_pending_gap());

  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.check_failures, 1);
  cl_assert_equal_i(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK - 10);
  cl_assert_equal_i(stats.frames_queued, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK + 1);
  cl_assert_equal_i(stats.frames_pending_send, stats.frames_queued);

  const uint32_t n = prv_drain_all();
  cl_assert_equal_i(n, stats.frames_queued);
  prv_assert_delivered(0, 2000, n - 1);
  cl_assert_equal_i(s_delivered[n - 1], 9000);
}

//! A record the receiver already has goes bad before its checkpoint: counted, never a gap.
void test_audio_companion_spool__external_corrupt_sent_record_on_trim(void) {
  prv_attach();
  prv_push_range(0, 300);
  cl_assert_equal_i(prv_drain_all(), 300);
  prv_flip_payload(prv_ext_record(0, 5));

  audio_companion_spool_trim_through(299);
  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.check_failures, 1);
  cl_assert_equal_i(stats.frames_queued, 0);
  cl_assert_equal_i(stats.frames_pending_send, 0);
  cl_assert_equal_i(stats.dropped_overflow_frames, 0);
  cl_assert(!audio_companion_spool_has_pending_gap());

  prv_push_range(300, 5);
  cl_assert_equal_i(prv_drain_all(), 5);
  prv_assert_delivered(0, 300, 5);
}

void test_audio_companion_spool__heap_corrupt_record_while_sending(void) {
  prv_push_range(0, 3 * FRAMES_PER_CHUNK);
  prv_flip_payload(prv_heap_record(0, 3));

  const uint32_t n = prv_drain_all();
  cl_assert_equal_i(n, 3 + 2 * FRAMES_PER_CHUNK);
  prv_assert_delivered(0, 0, 3);
  prv_assert_delivered(3, FRAMES_PER_CHUNK, 2 * FRAMES_PER_CHUNK);
  prv_assert_gap(3, FRAMES_PER_CHUNK - 3);
  cl_assert(!audio_companion_spool_has_pending_gap());

  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.check_failures, 1);
  cl_assert_equal_i(stats.dropped_overflow_frames, FRAMES_PER_CHUNK - 3);
  cl_assert_equal_i(stats.frames_queued, 3 + 2 * FRAMES_PER_CHUNK);

  // check_failures counts since init, not since reset.
  audio_companion_spool_reset();
  cl_assert_equal_i(prv_stats().check_failures, 1);
}

// A record that changes in the external RAM after it was read for sending, and before the batch
// is marked sent, is audio the receiver already has: it must not come back as a loss.
void test_audio_companion_spool__external_change_after_a_batch_was_read_is_not_loss(void) {
  prv_attach();
  prv_push_range(0, 20);
  uint32_t first_seq = 0;
  uint64_t first_sample = 0;
  uint8_t frame_count = 0;
  uint8_t payload[4096];
  size_t payload_len = 0;
  cl_assert(audio_companion_spool_peek_batch(1 << 20, DATA_HEADER_SIZE, &first_seq, &first_sample,
                                             &frame_count, payload, sizeof(payload), &payload_len));
  cl_assert_equal_i(frame_count, 20);
  prv_flip_payload(prv_ext_record(0, 7));
  audio_companion_spool_mark_sent_through(first_seq + frame_count - 1);

  AudioCompanionSpoolStats stats = prv_stats();
  cl_assert_equal_i(stats.frames_pending_send, 0);
  cl_assert_equal_i(stats.dropped_overflow_frames, 0);
  cl_assert(!audio_companion_spool_has_pending_gap());

  // Frames pushed after it, into the same chunk, still go out.
  prv_push_range(20, 5);
  cl_assert_equal_i(prv_drain_all(), 5);
  prv_assert_delivered(0, 20, 5);
}

// A batch that empties the spool leaves the drain on the tail, so frames pushed next are sent.
void test_audio_companion_spool__a_batch_that_empties_the_spool_keeps_draining_new_frames(void) {
  prv_push_range(0, 10);
  cl_assert_equal_i(prv_drain_all(), 10);
  prv_push_range(10, 3);
  cl_assert_equal_i(prv_stats().frames_pending_send, 3);
  cl_assert_equal_i(prv_drain_all(), 3);
  prv_assert_delivered(0, 10, 3);
}
