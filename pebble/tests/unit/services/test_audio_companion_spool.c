/* SPDX-License-Identifier: Apache-2.0 */

#include "fake_pbl_malloc.h"
#include "pebble/services/audio_companion_private.h"
#include "stubs_logging.h"

#include <string.h>

#include <pbl_test.h>
#include <pebble/services/audio_companion/spool.h>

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
    pbl_test_assert_eq(len, TEST_PAYLOAD_LEN);
    offset += sizeof(len);
    pbl_test_assert_eq(payload[offset], (uint8_t)(first_seq + i));
    offset += len;
  }
  pbl_test_assert_eq(offset, payload_len);
  pbl_test_assert(first_sample == prv_sample_index(first_seq));
  audio_companion_spool_mark_sent_through(first_seq + frame_count - 1);
  if (out_first_seq) {
    *out_first_seq = first_seq;
  }
  return frame_count;
}

PBL_TEST_SETUP(audio_companion_spool) {
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  audio_companion_spool_init();
}

PBL_TEST_TEARDOWN(audio_companion_spool) {
  fake_malloc_set_largest_free_block(~(size_t)0);
  audio_companion_spool_deinit();
  fake_pbl_malloc_check_net_allocs();
}

PBL_TEST(audio_companion_spool, push_then_drain_in_order) {
  prv_push_range(0, 10);
  pbl_test_assert_eq(audio_companion_spool_frames_pending_send(), 10);

  uint32_t first_seq = 0;
  uint8_t count = prv_drain_batch(1024, &first_seq);
  pbl_test_assert_eq(first_seq, 0);
  pbl_test_assert(count > 0 && count <= 10);
  uint8_t total = count;
  while ((count = prv_drain_batch(1024, &first_seq)) > 0) {
    pbl_test_assert_eq(first_seq, total);
    total += count;
  }
  pbl_test_assert_eq(total, 10);
  pbl_test_assert_eq(audio_companion_spool_frames_pending_send(), 0);

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.pushed_frames, 10);
  pbl_test_assert_eq(stats.frames_queued, 10); // sent but not yet checkpointed
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
}

PBL_TEST(audio_companion_spool, batch_respects_message_size_and_count_caps) {
  prv_push_range(0, 64);

  // Room for exactly 3 entries of (2 + 50) bytes after the 20-byte header.
  uint8_t count = prv_drain_batch(DATA_HEADER_SIZE + 3 * (2 + TEST_PAYLOAD_LEN) + 1, NULL);
  pbl_test_assert_eq(count, 3);

  // A huge budget is still capped at AUDIO_COMPANION_MAX_FRAMES_PER_DATA_MSG.
  count = prv_drain_batch(1 << 20, NULL);
  pbl_test_assert_eq(count, AUDIO_COMPANION_MAX_FRAMES_PER_DATA_MSG);
}

PBL_TEST(audio_companion_spool, checkpoint_trim_releases_and_drain_survives) {
  prv_push_range(0, 100);

  uint32_t first_seq = 0;
  uint8_t count = prv_drain_batch(1 << 20, &first_seq); // sends 0..31
  pbl_test_assert_eq(count, 32);

  // Receiver checkpoints through 20; frames 21..31 stay for possible resend.
  audio_companion_spool_trim_through(20);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.frames_queued, 79);

  // Next drain continues at 32 (trim must not disturb the cursor).
  count = prv_drain_batch(1 << 20, &first_seq);
  pbl_test_assert_eq(first_seq, 32);
  pbl_test_assert_eq(count, 32);
}

PBL_TEST(audio_companion_spool, rewind_resends_unacked_frames) {
  prv_push_range(0, 40);
  uint32_t first_seq = 0;
  pbl_test_assert_eq(prv_drain_batch(1 << 20, &first_seq), 32); // 0..31 sent
  audio_companion_spool_trim_through(15);                       // 0..15 persisted

  // Reconnect: everything not checkpointed must be resent, starting at 16.
  audio_companion_spool_rewind_unsent();
  pbl_test_assert_eq(audio_companion_spool_frames_pending_send(), 24);
  pbl_test_assert_eq(prv_drain_batch(1 << 20, &first_seq), 24);
  pbl_test_assert_eq(first_seq, 16);
}

PBL_TEST(audio_companion_spool, overflow_drops_oldest_and_merges_gap) {
  // Cap the spool at its floor: heap has no headroom beyond the reserve.
  audio_companion_spool_test_set_heap_free_bytes(0);

  // Floor is 2 chunks = 122 frames; push 200 so 78+ oldest frames must drop.
  prv_push_range(0, 200);

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.current_bytes <= SPOOL_FLOOR_BYTES);
  pbl_test_assert(stats.dropped_overflow_frames >= 78);

  AudioCompanionSpoolPendingGap gap;
  pbl_test_assert(audio_companion_spool_take_pending_gap(&gap));
  pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonSpoolOverflow);
  pbl_test_assert_eq(gap.first_missing_sequence, 0);
  pbl_test_assert(gap.first_missing_sample_index == 0);
  pbl_test_assert_eq(gap.missing_frame_count, stats.dropped_overflow_frames);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  // The retained window is the *newest* audio ending at sequence 199.
  uint32_t first_seq = 0;
  pbl_test_assert(prv_drain_batch(1 << 20, &first_seq) > 0);
  pbl_test_assert_eq(first_seq, gap.first_missing_sequence + gap.missing_frame_count);
  uint8_t count;
  uint32_t last_first = first_seq;
  while ((count = prv_drain_batch(1 << 20, &last_first)) > 0) {
    first_seq = last_first + count;
  }
  pbl_test_assert_eq(first_seq, 200);
}

PBL_TEST(audio_companion_spool, pending_gaps_do_not_merge_different_reasons) {
  audio_companion_spool_record_gap(10, 5, prv_sample_index(10),
                                   AudioCompanionGapReasonSilenceSuppressed);
  audio_companion_spool_record_gap(15, 2, prv_sample_index(15), AudioCompanionGapReasonMicConflict);

  AudioCompanionSpoolPendingGap gap;
  pbl_test_assert(audio_companion_spool_take_pending_gap(&gap));
  pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonSilenceSuppressed);
  pbl_test_assert_eq(gap.first_missing_sequence, 10);
  pbl_test_assert_eq(gap.missing_frame_count, 5);

  pbl_test_assert(audio_companion_spool_take_pending_gap(&gap));
  pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonMicConflict);
  pbl_test_assert_eq(gap.first_missing_sequence, 15);
  pbl_test_assert_eq(gap.missing_frame_count, 2);

  pbl_test_assert(!audio_companion_spool_has_pending_gap());
}

PBL_TEST(audio_companion_spool, trims_optional_chunks_under_heap_pressure) {
  // Plenty of heap: the spool may grow past the floor toward the ceiling.
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  prv_push_range(0, FRAMES_PER_CHUNK * 4);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.current_bytes > SPOOL_FLOOR_BYTES);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);

  // Heap pressure: the next spool touch releases optional chunks back to the
  // floor before accepting new audio.
  audio_companion_spool_test_set_heap_free_bytes(SPOOL_HEAP_RESERVE_BYTES - 1);
  prv_push_range(FRAMES_PER_CHUNK * 4, FRAMES_PER_CHUNK * 2);
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.current_bytes <= SPOOL_FLOOR_BYTES);
  pbl_test_assert(stats.dropped_overflow_frames > 0);
  pbl_test_assert(audio_companion_spool_has_pending_gap());
}

PBL_TEST(audio_companion_spool, pressure_policy_can_trim_without_push) {
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  prv_push_range(0, FRAMES_PER_CHUNK * 5);

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.current_bytes > SPOOL_FLOOR_BYTES);

  audio_companion_spool_test_set_heap_free_bytes(SPOOL_HEAP_RESERVE_BYTES - 1);
  audio_companion_spool_apply_pressure_policy();

  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.current_bytes <= SPOOL_FLOOR_BYTES);
  pbl_test_assert(stats.dropped_overflow_frames > 0);
  pbl_test_assert(audio_companion_spool_has_pending_gap());
}

PBL_TEST(audio_companion_spool, never_exceeds_ceiling) {
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  prv_push_range(0, FRAMES_PER_CHUNK * (MAX_CHUNKS + 4));
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.current_bytes <= SPOOL_CEILING_BYTES);
  pbl_test_assert(stats.high_water_bytes <= SPOOL_CEILING_BYTES);
  pbl_test_assert(stats.dropped_overflow_frames > 0);
}

PBL_TEST(audio_companion_spool, trim_frees_emptied_chunks) {
  audio_companion_spool_test_set_heap_free_bytes(UINT32_MAX);
  prv_push_range(0, FRAMES_PER_CHUNK * 3);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  const uint32_t grown_bytes = stats.current_bytes;
  pbl_test_assert(grown_bytes >= 3 * 4096);

  // Drain and checkpoint everything: chunks must be returned to the heap.
  uint32_t first_seq = 0;
  while (prv_drain_batch(1 << 20, &first_seq) > 0) {
  }
  audio_companion_spool_trim_through(FRAMES_PER_CHUNK * 3 - 1);
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.frames_queued, 0);
  pbl_test_assert(stats.current_bytes < grown_bytes);

  // The spool must still accept and deliver new frames afterwards.
  prv_push_range(1000, 5);
  pbl_test_assert_eq(prv_drain_batch(1 << 20, &first_seq), 5);
  pbl_test_assert_eq(first_seq, 1000);
}

PBL_TEST(audio_companion_spool, explicit_gap_records_merge) {
  audio_companion_spool_record_gap(10, 5, prv_sample_index(10), AudioCompanionGapReasonMicConflict);
  // A contiguous same-reason gap merges into the pending record (different reasons stay separate,
  // see pending_gaps_do_not_merge_different_reasons).
  audio_companion_spool_record_gap(15, 3, prv_sample_index(15), AudioCompanionGapReasonMicConflict);

  AudioCompanionSpoolPendingGap gap;
  pbl_test_assert(audio_companion_spool_take_pending_gap(&gap));
  pbl_test_assert_eq(gap.first_missing_sequence, 10);
  pbl_test_assert_eq(gap.missing_frame_count, 8);
  pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonMicConflict);

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.gap_records, 1);
}

//! A ring fill whose sequence space has holes (a pause or suppressed silence consumed sequence
//! numbers without pushing frames) must report one record per contiguous run of lost frames,
//! never one span stretched across the hole.
PBL_TEST(audio_companion_spool, overflow_gap_splits_at_sequence_holes) {
  audio_companion_spool_test_set_heap_free_bytes(0); // pin the spool at its 2-chunk floor

  // Three runs separated by 1000-sequence holes, 100 frames each. Only the newest ~122 frames
  // survive, so the first run and part of the second are dropped by the ring.
  for (uint32_t run = 0; run < 3; run++) {
    prv_push_range(run * 1000, 100);
  }

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.dropped_overflow_frames > 0);
  pbl_test_assert_eq(stats.gap_coalesced_frames, 0);

  // Every reported range must lie inside a run that was actually pushed, and the reported frames
  // must add up to exactly what the ring dropped.
  uint32_t reported = 0;
  AudioCompanionSpoolPendingGap gap;
  uint32_t previous_end = 0;
  while (audio_companion_spool_take_pending_gap(&gap)) {
    pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonSpoolOverflow);
    pbl_test_assert(gap.missing_frame_count > 0);
    const uint32_t run = gap.first_missing_sequence / 1000;
    const uint32_t offset_in_run = gap.first_missing_sequence % 1000;
    pbl_test_assert(run < 3);
    // The whole claimed range stays within the 100 frames that run actually contained.
    pbl_test_assert(offset_in_run + gap.missing_frame_count <= 100);
    pbl_test_assert(gap.first_missing_sample_index == prv_sample_index(gap.first_missing_sequence));
    pbl_test_assert(gap.first_missing_sequence >= previous_end); // sorted, non-overlapping
    previous_end = gap.first_missing_sequence + gap.missing_frame_count;
    reported += gap.missing_frame_count;
  }
  pbl_test_assert_eq(reported, stats.dropped_overflow_frames);
}

//! Loss that arrives while the pending table is full must keep its own range instead of being
//! added to whatever record happens to be newest.
PBL_TEST(audio_companion_spool, full_gap_table_keeps_ranges_truthful) {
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
    pbl_test_assert(gap.first_missing_sequence >= previous_end);
    previous_end = gap.first_missing_sequence + gap.missing_frame_count;
    if (gap.reason != AudioCompanionGapReasonSpoolOverflow) {
      // No pre-existing record may be stretched over the new loss at 90000.
      pbl_test_assert(previous_end <= 90000);
      continue;
    }
    // The new loss kept its own range exactly.
    pbl_test_assert_eq(gap.first_missing_sequence, 90000);
    pbl_test_assert_eq(gap.missing_frame_count, 7);
    found_new = true;
  }
  pbl_test_assert(found_new);

  // The fold that freed the slot is accounted, not silent.
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert(stats.gap_coalesced_frames > 0);
}

//! Suppressed silence must never absorb genuine loss: the phone renders silence as "quiet" and
//! hides it from the coverage timeline, so a fold in that direction would erase real loss.
PBL_TEST(audio_companion_spool, fold_never_reports_loss_as_silence) {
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
  pbl_test_assert(silence_frames <= (AUDIO_COMPANION_MAX_PENDING_GAPS / 2) * 5);
}

//! Records that abut each other merge exactly, regardless of which slot holds the neighbour and
//! which side the new loss lands on.
PBL_TEST(audio_companion_spool, exact_merge_finds_any_slot_either_direction) {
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
  pbl_test_assert(audio_companion_spool_take_pending_gap(&gap));
  pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonMicConflict);
  pbl_test_assert_eq(gap.first_missing_sequence, 100);
  pbl_test_assert_eq(gap.missing_frame_count, 8);

  pbl_test_assert(audio_companion_spool_take_pending_gap(&gap));
  pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonSilenceSuppressed);
  pbl_test_assert_eq(gap.first_missing_sequence, 495);
  pbl_test_assert_eq(gap.missing_frame_count, 10);
  pbl_test_assert(gap.first_missing_sample_index == prv_sample_index(495));

  pbl_test_assert(!audio_companion_spool_has_pending_gap());
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.gap_coalesced_frames, 0);
}

PBL_TEST(audio_companion_spool, variable_length_payloads_roundtrip) {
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
  pbl_test_assert(audio_companion_spool_peek_batch(1 << 20, DATA_HEADER_SIZE, &first_seq,
                                                   &first_sample, &frame_count, buf, sizeof(buf),
                                                   &buf_len));
  pbl_test_assert_eq(frame_count, 5);
  size_t offset = 0;
  for (uint32_t i = 0; i < 5; i++) {
    uint16_t len;
    memcpy(&len, &buf[offset], sizeof(len));
    pbl_test_assert_eq(len, lengths[i]);
    offset += sizeof(len);
    pbl_test_assert_eq(buf[offset], 0xA0 + i);
    pbl_test_assert_eq(buf[offset + len - 1], 0xA0 + i);
    offset += len;
  }
  pbl_test_assert_eq(offset, buf_len);
}

PBL_TEST(audio_companion_spool, reset_clears_everything) {
  prv_push_range(0, 100);
  audio_companion_spool_record_gap(5, 2, 0, AudioCompanionGapReasonMicConflict);
  audio_companion_spool_reset();

  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.pushed_frames, 0);
  pbl_test_assert_eq(stats.frames_queued, 0);
  pbl_test_assert_eq(stats.current_bytes, 0);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());
  pbl_test_assert_eq(audio_companion_spool_frames_pending_send(), 0);
}

// Recycling a chunk is not loss when the drain already sent everything in it. In steady state
// the spool sits at its floor with the head chunk full of frames the receiver holds and has
// simply not checkpoint-trimmed yet; reporting those as an overflow gap told the phone it had
// lost audio it was storing -- ~30 frames every 300 on 2026-09-09, 10% of the day drawn as
// missing while every sequence number was on disk.
PBL_TEST(audio_companion_spool, recycling_sent_frames_records_no_gap) {
  audio_companion_spool_test_set_heap_free_bytes(0); // pin the spool at its 2-chunk floor
  prv_push_range(0, FRAMES_PER_CHUNK * 2);

  // The receiver took all of it (sent, not yet trimmed by a checkpoint).
  uint32_t first_seq = 0;
  while (prv_drain_batch(1 << 20, &first_seq) > 0) {
  }
  pbl_test_assert_eq(audio_companion_spool_frames_pending_send(), 0);

  // More audio recycles the head chunk: delivered frames, so no gap and no drop.
  prv_push_range(FRAMES_PER_CHUNK * 2, FRAMES_PER_CHUNK);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  // The new frames drain in order, straight after what was already sent.
  pbl_test_assert(prv_drain_batch(1 << 20, &first_seq) > 0);
  pbl_test_assert_eq(first_seq, FRAMES_PER_CHUNK * 2);
}

// ...and when the recycled chunk is only partly sent, the gap names exactly the unsent tail.
PBL_TEST(audio_companion_spool, recycling_reports_only_the_unsent_tail) {
  audio_companion_spool_test_set_heap_free_bytes(0);
  prv_push_range(0, FRAMES_PER_CHUNK * 2);

  // Send some, but not all, of the head chunk: small messages so the cursor stops inside it.
  const size_t small_message = DATA_HEADER_SIZE + 4 * (sizeof(uint16_t) + TEST_PAYLOAD_LEN);
  uint32_t sent = 0;
  uint32_t first_seq = 0;
  while (sent < FRAMES_PER_CHUNK / 2) {
    const uint8_t count = prv_drain_batch(small_message, &first_seq);
    pbl_test_assert(count > 0);
    sent += count;
  }
  pbl_test_assert(sent < FRAMES_PER_CHUNK);

  prv_push_range(FRAMES_PER_CHUNK * 2, FRAMES_PER_CHUNK);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  pbl_test_assert_eq(stats.dropped_overflow_frames, FRAMES_PER_CHUNK - sent);

  AudioCompanionSpoolPendingGap gap;
  pbl_test_assert(audio_companion_spool_take_pending_gap(&gap));
  pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonSpoolOverflow);
  pbl_test_assert_eq(gap.first_missing_sequence, sent);
  pbl_test_assert_eq(gap.missing_frame_count, FRAMES_PER_CHUNK - sent);
  pbl_test_assert(gap.first_missing_sample_index == prv_sample_index(sent));
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  // The drain resumes at the first surviving frame: the start of the second chunk.
  pbl_test_assert(prv_drain_batch(1 << 20, &first_seq) > 0);
  pbl_test_assert_eq(first_seq, FRAMES_PER_CHUNK);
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
  pbl_test_assert(audio_companion_spool_set_external_region(s_region, sizeof(s_region)));
  pbl_test_assert(audio_companion_spool_uses_external_region());
}

//! Record k of external slot `slot` (slots fill in order from 0; every record is RECORD_BYTES).
static uint8_t *prv_ext_record(uint32_t slot, uint32_t k) {
  return &s_region[slot * EXT_CHUNK_BYTES + k * RECORD_BYTES];
}

static uint8_t *prv_heap_record(uint32_t chunk, uint32_t k) {
  uint8_t *data = audio_companion_spool_test_chunk_data(chunk);
  pbl_test_assert(data != NULL);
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
      pbl_test_assert(n < (sizeof(s_delivered) / sizeof(s_delivered[0])));
      s_delivered[n++] = first_seq + i;
    }
  }
  return n;
}

static void prv_assert_delivered(uint32_t at, uint32_t first_seq, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    pbl_test_assert_eq(s_delivered[at + i], first_seq + i);
  }
}

static void prv_assert_gap(uint32_t first_seq, uint32_t count) {
  AudioCompanionSpoolPendingGap gap;
  pbl_test_assert(audio_companion_spool_take_pending_gap(&gap));
  pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonSpoolOverflow);
  pbl_test_assert_eq(gap.first_missing_sequence, first_seq);
  pbl_test_assert_eq(gap.missing_frame_count, count);
  pbl_test_assert(gap.first_missing_sample_index == prv_sample_index(first_seq));
}

static AudioCompanionSpoolStats prv_stats(void) {
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  return stats;
}

PBL_TEST(audio_companion_spool, external_attach_and_detach_rules) {
  pbl_test_assert(!audio_companion_spool_uses_external_region());
  pbl_test_assert(!prv_stats().external);
  pbl_test_assert_eq(prv_stats().capacity_bytes, SPOOL_CEILING_BYTES);

  prv_push_one(0);

  // Sent and checkpointed: the heap keeps an empty tail chunk, which the switch releases.
  prv_drain_all();
  audio_companion_spool_trim_through(0);
  audio_companion_spool_record_gap(50, 2, prv_sample_index(50), AudioCompanionGapReasonMicConflict);
  const AudioCompanionSpoolStats before = prv_stats();
  pbl_test_assert_eq(before.frames_queued, 0);
  pbl_test_assert(before.current_bytes > 0);

  // Too small: two whole external chunks are needed.
  pbl_test_assert(!audio_companion_spool_set_external_region(s_region, 2 * EXT_CHUNK_BYTES - 1));
  pbl_test_assert(!audio_companion_spool_uses_external_region());

  prv_attach();
  AudioCompanionSpoolStats after = prv_stats();
  pbl_test_assert(after.external);
  pbl_test_assert_eq(after.capacity_bytes, sizeof(s_region));
  pbl_test_assert_eq(after.current_bytes, 0);
  // Counters and pending gaps survive the switch.
  pbl_test_assert_eq(after.pushed_frames, before.pushed_frames);
  pbl_test_assert_eq(after.gap_records, before.gap_records);
  pbl_test_assert_eq(after.high_water_bytes, before.high_water_bytes);
  pbl_test_assert(audio_companion_spool_has_pending_gap());

  prv_push_one(1);
  pbl_test_assert(!audio_companion_spool_set_external_region(NULL, 0));
  pbl_test_assert(audio_companion_spool_uses_external_region());
  prv_drain_all();
  audio_companion_spool_trim_through(1);
  pbl_test_assert(audio_companion_spool_set_external_region(NULL, 0));
  pbl_test_assert(!audio_companion_spool_uses_external_region());
  pbl_test_assert_eq(prv_stats().pushed_frames, 2);
  pbl_test_assert(audio_companion_spool_has_pending_gap());

  // The bookkeeping allocation can fail: stay on the heap.
  fake_malloc_set_largest_free_block(16);
  pbl_test_assert(!audio_companion_spool_set_external_region(s_region, sizeof(s_region)));
  pbl_test_assert(!audio_companion_spool_uses_external_region());
  fake_malloc_set_largest_free_block(~(size_t)0);

  // Still works on the heap afterwards.
  prv_push_range(10, 3);
  pbl_test_assert_eq(prv_drain_all(), 3);
}

PBL_TEST(audio_companion_spool, what_the_heap_holds_moves_to_the_region) {
  // Wherever the checkpoint and the last sent frame are: inside a chunk, at the edge between two
  // heap chunks or two external ones, nothing sent yet, and everything sent.
  static const struct {
    uint32_t confirmed;
    uint32_t sent;
  } cases[] = {
    {0, 0},
    {0, 7},
    {100, 300},
    {FRAMES_PER_CHUNK, 2 * FRAMES_PER_CHUNK},
    {0, EXT_FRAMES_PER_CHUNK},
    {70, 70 + EXT_FRAMES_PER_CHUNK},
    {300, 700},
    {699, 700},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    const uint32_t confirmed = cases[i].confirmed;
    const uint32_t sent = cases[i].sent;
    audio_companion_spool_init();
    prv_push_range(0, 700);
    if (sent > 0) {
      audio_companion_spool_mark_sent_through(sent - 1);
    }
    if (confirmed > 0) {
      audio_companion_spool_trim_through(confirmed - 1);
    }
    const AudioCompanionSpoolStats before = prv_stats();
    prv_attach();
    const AudioCompanionSpoolStats after = prv_stats();
    pbl_test_assert_eq(after.frames_queued, before.frames_queued);
    pbl_test_assert_eq(after.frames_pending_send, 700 - sent);
    pbl_test_assert_eq(after.pushed_frames, before.pushed_frames);
    pbl_test_assert_eq(after.current_bytes, (700 - confirmed + EXT_FRAMES_PER_CHUNK - 1) /
                                                EXT_FRAMES_PER_CHUNK * EXT_CHUNK_BYTES);

    // It goes on where it was, with what is captured from now on behind it.
    prv_push_range(700, 600);
    pbl_test_assert_eq(prv_drain_all(), 1300 - sent);
    prv_assert_delivered(0, sent, 1300 - sent);
    // And everything not confirmed can still be sent again.
    audio_companion_spool_rewind_unsent();
    pbl_test_assert_eq(prv_drain_all(), 1300 - confirmed);
    prv_assert_delivered(0, confirmed, 1300 - confirmed);
    audio_companion_spool_trim_through(1299);
    pbl_test_assert_eq(prv_stats().frames_queued, 0);
    pbl_test_assert_eq(prv_stats().check_failures, 0);
    pbl_test_assert(!audio_companion_spool_has_pending_gap());
    pbl_test_assert(audio_companion_spool_set_external_region(NULL, 0));
  }
}

PBL_TEST(audio_companion_spool, a_bad_record_does_not_move) {
  prv_push_range(0, 3 * FRAMES_PER_CHUNK);
  audio_companion_spool_mark_sent_through(9);
  prv_flip_payload(prv_heap_record(1, 20));
  prv_attach();
  const uint32_t lost = FRAMES_PER_CHUNK - 20;
  prv_assert_gap(FRAMES_PER_CHUNK + 20, lost);
  pbl_test_assert_eq(prv_drain_all(), 3 * FRAMES_PER_CHUNK - 10 - lost);
  prv_assert_delivered(0, 10, FRAMES_PER_CHUNK + 10);
  prv_assert_delivered(FRAMES_PER_CHUNK + 10, 2 * FRAMES_PER_CHUNK, FRAMES_PER_CHUNK);

  // One the drain had passed: the receiver has those, and only the rest is loss.
  audio_companion_spool_init();
  prv_push_range(0, 2 * FRAMES_PER_CHUNK);
  audio_companion_spool_mark_sent_through(29);
  prv_corrupt_length(prv_heap_record(0, 5));
  prv_attach();
  prv_assert_gap(30, FRAMES_PER_CHUNK - 30);
  pbl_test_assert_eq(prv_drain_all(), FRAMES_PER_CHUNK);
  prv_assert_delivered(0, FRAMES_PER_CHUNK, FRAMES_PER_CHUNK);
}

PBL_TEST(audio_companion_spool, a_region_too_small_for_what_is_held_changes_nothing) {
  prv_push_range(0, 2 * EXT_FRAMES_PER_CHUNK + 1);
  audio_companion_spool_mark_sent_through(99);
  pbl_test_assert(!audio_companion_spool_set_external_region(s_region, 2 * EXT_CHUNK_BYTES));
  pbl_test_assert(!audio_companion_spool_uses_external_region());
  pbl_test_assert_eq(prv_drain_all(), 2 * EXT_FRAMES_PER_CHUNK + 1 - 100);
  audio_companion_spool_rewind_unsent();
  pbl_test_assert_eq(prv_drain_all(), 2 * EXT_FRAMES_PER_CHUNK + 1);
}

PBL_TEST(audio_companion_spool, external_holds_more_than_heap_and_ignores_pressure) {
  audio_companion_spool_test_set_heap_free_bytes(0); // the heap backing would sit at its floor
  prv_attach();
  prv_push_range(0, EXT_CAPACITY_FRAMES);

  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
  pbl_test_assert_eq(stats.frames_queued, EXT_CAPACITY_FRAMES);
  pbl_test_assert_eq(stats.current_bytes, sizeof(s_region));
  pbl_test_assert(stats.current_bytes > SPOOL_CEILING_BYTES);
  pbl_test_assert_eq(stats.high_water_bytes, sizeof(s_region));

  audio_companion_spool_apply_pressure_policy();
  stats = prv_stats();
  pbl_test_assert_eq(stats.frames_queued, EXT_CAPACITY_FRAMES);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  pbl_test_assert_eq(prv_drain_all(), EXT_CAPACITY_FRAMES);
  prv_assert_delivered(0, 0, EXT_CAPACITY_FRAMES);
}

PBL_TEST(audio_companion_spool, external_full_drops_oldest_unsent_as_gap) {
  prv_attach();
  prv_push_range(0, EXT_CAPACITY_FRAMES + 10);

  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK);
  pbl_test_assert_eq(stats.frames_queued, EXT_CAPACITY_FRAMES + 10 - EXT_FRAMES_PER_CHUNK);
  pbl_test_assert_eq(stats.frames_pending_send, stats.frames_queued);
  pbl_test_assert_eq(stats.current_bytes, sizeof(s_region));
  prv_assert_gap(0, EXT_FRAMES_PER_CHUNK);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  const uint32_t n = prv_drain_all();
  pbl_test_assert_eq(n, stats.frames_queued);
  prv_assert_delivered(0, EXT_FRAMES_PER_CHUNK, n);
}

PBL_TEST(audio_companion_spool, external_full_drops_sent_frames_silently) {
  prv_attach();
  prv_push_range(0, EXT_CAPACITY_FRAMES);

  // Partly sent head chunk: the unsent tail of it is the gap.
  for (int i = 0; i < 4; i++) {
    pbl_test_assert_eq(prv_drain_batch(1 << 20, NULL), 32); // 0..127 sent
  }
  prv_push_one(EXT_CAPACITY_FRAMES);
  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK - 128);
  pbl_test_assert_eq(stats.frames_queued, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK + 1);
  pbl_test_assert_eq(stats.frames_pending_send, stats.frames_queued);
  prv_assert_gap(128, EXT_FRAMES_PER_CHUNK - 128);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  // Head chunk fully sent (and some of the next): recycling it is no loss.
  const uint32_t batches = EXT_FRAMES_PER_CHUNK / 32 + 1;
  for (uint32_t i = 0; i < batches; i++) {
    pbl_test_assert_eq(prv_drain_batch(1 << 20, NULL), 32);
  }
  const uint32_t sent_through = EXT_FRAMES_PER_CHUNK + 32 * batches - 1;
  const uint32_t sent_of_next = sent_through + 1 - 2 * EXT_FRAMES_PER_CHUNK;
  // Fill the recycled tail (it holds one frame), then one more recycles the head.
  prv_push_range(EXT_CAPACITY_FRAMES + 1, EXT_FRAMES_PER_CHUNK);
  stats = prv_stats();
  pbl_test_assert_eq(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK - 128);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());
  pbl_test_assert_eq(stats.frames_queued, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK + 1);
  pbl_test_assert_eq(stats.frames_pending_send, stats.frames_queued - sent_of_next);

  const uint32_t n = prv_drain_all();
  pbl_test_assert_eq(n, stats.frames_pending_send);
  prv_assert_delivered(0, sent_through + 1, n);
}

PBL_TEST(audio_companion_spool, external_trim_rewind_and_batches_across_chunks) {
  prv_attach();
  const uint32_t total = 4 * EXT_FRAMES_PER_CHUNK + 8; // five chunks
  prv_push_range(0, total);

  // Past the first two chunks.
  const uint32_t batches = 2 * EXT_FRAMES_PER_CHUNK / 32 + 4;
  uint32_t first_seq = 0;
  for (uint32_t i = 0; i < batches; i++) {
    pbl_test_assert_eq(prv_drain_batch(1 << 20, &first_seq), 32);
    pbl_test_assert_eq(first_seq, i * 32); // contiguous across chunk boundaries
  }

  const uint32_t trim = 2 * EXT_FRAMES_PER_CHUNK + 4;
  const uint32_t kept = total - 1 - trim;
  audio_companion_spool_trim_through(trim);
  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.frames_queued, kept);
  pbl_test_assert_eq(stats.frames_pending_send, total - 32 * batches);
  pbl_test_assert_eq(stats.current_bytes, 3 * EXT_CHUNK_BYTES); // two emptied chunks released

  audio_companion_spool_rewind_unsent();
  pbl_test_assert_eq(audio_companion_spool_frames_pending_send(), kept);
  pbl_test_assert_eq(prv_drain_all(), kept);
  prv_assert_delivered(0, trim + 1, kept);

  // Fully checkpointed: chunks go back to the region and are reused.
  audio_companion_spool_trim_through(total - 1);
  pbl_test_assert_eq(prv_stats().frames_queued, 0);
  prv_push_range(2 * total, EXT_CAPACITY_FRAMES);
  stats = prv_stats();
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
  pbl_test_assert_eq(prv_drain_all(), EXT_CAPACITY_FRAMES);
  prv_assert_delivered(0, 2 * total, EXT_CAPACITY_FRAMES);
}

PBL_TEST(audio_companion_spool, external_reset_keeps_region) {
  prv_attach();
  prv_push_range(0, 1000);
  audio_companion_spool_reset();

  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert(stats.external);
  pbl_test_assert_eq(stats.frames_queued, 0);
  pbl_test_assert_eq(stats.current_bytes, 0);
  pbl_test_assert_eq(stats.pushed_frames, 0);

  prv_push_range(5000, EXT_CAPACITY_FRAMES);
  pbl_test_assert_eq(prv_stats().dropped_overflow_frames, 0);
  pbl_test_assert_eq(prv_drain_all(), EXT_CAPACITY_FRAMES);
  prv_assert_delivered(0, 5000, EXT_CAPACITY_FRAMES);
}

//! Runs of 100 frames 1000 sequences apart: runs straddle chunk boundaries, chunks hold several
//! runs, and the ring overflows.
PBL_TEST(audio_companion_spool, external_sequence_holes_within_and_across_chunks) {
  prv_attach();
  const uint32_t runs = 50;
  for (uint32_t run = 0; run < runs; run++) {
    prv_push_range(run * 1000, 100);
  }
  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert(stats.dropped_overflow_frames > 0);
  pbl_test_assert_eq(stats.dropped_overflow_frames + stats.frames_queued, runs * 100);

  uint32_t reported = 0;
  uint32_t previous_end = 0;
  AudioCompanionSpoolPendingGap gap;
  while (audio_companion_spool_take_pending_gap(&gap)) {
    pbl_test_assert_eq(gap.reason, AudioCompanionGapReasonSpoolOverflow);
    pbl_test_assert(gap.first_missing_sequence % 1000 + gap.missing_frame_count <= 100);
    pbl_test_assert(gap.first_missing_sequence >= previous_end);
    pbl_test_assert(gap.first_missing_sample_index == prv_sample_index(gap.first_missing_sequence));
    previous_end = gap.first_missing_sequence + gap.missing_frame_count;
    reported += gap.missing_frame_count;
  }
  pbl_test_assert_eq(reported, stats.dropped_overflow_frames);

  // Batches never cross a hole, and everything retained arrives.
  uint32_t delivered = 0;
  uint32_t first_seq = 0;
  uint8_t count;
  while ((count = prv_drain_batch(1 << 20, &first_seq)) > 0) {
    pbl_test_assert_eq(first_seq / 1000, (first_seq + count - 1) / 1000);
    delivered += count;
  }
  pbl_test_assert_eq(delivered, stats.frames_queued);
}

// ---------------------------------------------------------------------------------------------
// Corruption

PBL_TEST(audio_companion_spool, external_corrupt_payload_while_sending) {
  prv_attach();
  prv_push_range(0, 3 * EXT_FRAMES_PER_CHUNK); // chunks 0..2, chunk 2 is the tail

  // The drain cursor is mid-chunk when the bad record is reached.
  const size_t five = DATA_HEADER_SIZE + 5 * (sizeof(uint16_t) + TEST_PAYLOAD_LEN);
  pbl_test_assert_eq(prv_drain_batch(five, NULL), 5);
  prv_flip_payload(prv_ext_record(0, 10));
  prv_flip_payload(prv_ext_record(2, 100));

  const uint32_t n = prv_drain_all();
  pbl_test_assert_eq(n, 5 + EXT_FRAMES_PER_CHUNK + 100);
  prv_assert_delivered(0, 5, 5);
  prv_assert_delivered(5, EXT_FRAMES_PER_CHUNK, EXT_FRAMES_PER_CHUNK + 100);

  prv_assert_gap(10, EXT_FRAMES_PER_CHUNK - 10);
  prv_assert_gap(2 * EXT_FRAMES_PER_CHUNK + 100, EXT_FRAMES_PER_CHUNK - 100);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.check_failures, 2);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 2 * EXT_FRAMES_PER_CHUNK - 110);
  pbl_test_assert_eq(stats.frames_queued, 3 * EXT_FRAMES_PER_CHUNK - stats.dropped_overflow_frames);
  pbl_test_assert_eq(stats.frames_pending_send, 0);

  // The truncated tail takes new frames and they deliver.
  const uint32_t next = 4 * EXT_FRAMES_PER_CHUNK;
  prv_push_range(next, 50);
  pbl_test_assert_eq(prv_drain_all(), 50);
  prv_assert_delivered(0, next, 50);
  audio_companion_spool_trim_through(next + 49);
  pbl_test_assert_eq(prv_stats().frames_queued, 0);
}

PBL_TEST(audio_companion_spool, external_corrupt_length_of_first_record_while_sending) {
  prv_attach();
  prv_push_range(0, 3 * EXT_FRAMES_PER_CHUNK);
  prv_corrupt_length(prv_ext_record(1, 0));

  const uint32_t n = prv_drain_all();
  pbl_test_assert_eq(n, 2 * EXT_FRAMES_PER_CHUNK);
  prv_assert_delivered(0, 0, EXT_FRAMES_PER_CHUNK);
  prv_assert_delivered(EXT_FRAMES_PER_CHUNK, 2 * EXT_FRAMES_PER_CHUNK, EXT_FRAMES_PER_CHUNK);
  prv_assert_gap(EXT_FRAMES_PER_CHUNK, EXT_FRAMES_PER_CHUNK);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.check_failures, 1);
  pbl_test_assert_eq(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK);
  pbl_test_assert_eq(stats.frames_queued, 2 * EXT_FRAMES_PER_CHUNK);
  pbl_test_assert_eq(stats.frames_pending_send, 0);
}

PBL_TEST(audio_companion_spool, external_corrupt_first_record_of_recycled_chunk) {
  prv_attach();
  prv_push_range(0, EXT_CAPACITY_FRAMES);
  prv_flip_payload(prv_ext_record(0, 0));

  prv_push_one(EXT_CAPACITY_FRAMES); // recycles chunk 0
  prv_assert_gap(0, EXT_FRAMES_PER_CHUNK);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());
  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.check_failures, 1);
  pbl_test_assert_eq(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK);
  pbl_test_assert_eq(stats.frames_queued, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK + 1);
  pbl_test_assert_eq(stats.frames_pending_send, stats.frames_queued);

  pbl_test_assert_eq(prv_drain_all(), stats.frames_queued);
  prv_assert_delivered(0, EXT_FRAMES_PER_CHUNK, stats.frames_queued);
}

//! A bad record in the middle of a recycled chunk makes the rest of it one gap through the
//! chunk's last sequence, holes included, instead of the per-run gaps a clean walk reports.
PBL_TEST(audio_companion_spool, external_corrupt_middle_record_of_recycled_chunk) {
  prv_attach();
  prv_push_range(0, 100);
  prv_push_range(1000, EXT_FRAMES_PER_CHUNK - 100);
  const uint32_t chunk_0_last = 1000 + EXT_FRAMES_PER_CHUNK - 100 - 1;
  prv_push_range(2000, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK);
  const size_t ten = DATA_HEADER_SIZE + 10 * (sizeof(uint16_t) + TEST_PAYLOAD_LEN);
  pbl_test_assert_eq(prv_drain_batch(ten, NULL), 10); // 0..9 sent
  prv_corrupt_length(prv_ext_record(0, 50));

  prv_push_one(9000); // recycles chunk 0
  prv_assert_gap(10, chunk_0_last - 10 + 1);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.check_failures, 1);
  pbl_test_assert_eq(stats.dropped_overflow_frames, EXT_FRAMES_PER_CHUNK - 10);
  pbl_test_assert_eq(stats.frames_queued, EXT_CAPACITY_FRAMES - EXT_FRAMES_PER_CHUNK + 1);
  pbl_test_assert_eq(stats.frames_pending_send, stats.frames_queued);

  const uint32_t n = prv_drain_all();
  pbl_test_assert_eq(n, stats.frames_queued);
  prv_assert_delivered(0, 2000, n - 1);
  pbl_test_assert_eq(s_delivered[n - 1], 9000);
}

//! A record the receiver already has goes bad before its checkpoint: counted, never a gap.
PBL_TEST(audio_companion_spool, external_corrupt_sent_record_on_trim) {
  prv_attach();
  prv_push_range(0, 300);
  pbl_test_assert_eq(prv_drain_all(), 300);
  prv_flip_payload(prv_ext_record(0, 5));

  audio_companion_spool_trim_through(299);
  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.check_failures, 1);
  pbl_test_assert_eq(stats.frames_queued, 0);
  pbl_test_assert_eq(stats.frames_pending_send, 0);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  prv_push_range(300, 5);
  pbl_test_assert_eq(prv_drain_all(), 5);
  prv_assert_delivered(0, 300, 5);
}

PBL_TEST(audio_companion_spool, heap_corrupt_record_while_sending) {
  prv_push_range(0, 3 * FRAMES_PER_CHUNK);
  prv_flip_payload(prv_heap_record(0, 3));

  const uint32_t n = prv_drain_all();
  pbl_test_assert_eq(n, 3 + 2 * FRAMES_PER_CHUNK);
  prv_assert_delivered(0, 0, 3);
  prv_assert_delivered(3, FRAMES_PER_CHUNK, 2 * FRAMES_PER_CHUNK);
  prv_assert_gap(3, FRAMES_PER_CHUNK - 3);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.check_failures, 1);
  pbl_test_assert_eq(stats.dropped_overflow_frames, FRAMES_PER_CHUNK - 3);
  pbl_test_assert_eq(stats.frames_queued, 3 + 2 * FRAMES_PER_CHUNK);

  // check_failures counts since init, not since reset.
  audio_companion_spool_reset();
  pbl_test_assert_eq(prv_stats().check_failures, 1);
}

// A record that changes in the external RAM after it was read for sending, and before the batch
// is marked sent, is audio the receiver already has: it must not come back as a loss.
PBL_TEST(audio_companion_spool, external_change_after_a_batch_was_read_is_not_loss) {
  prv_attach();
  prv_push_range(0, 20);
  uint32_t first_seq = 0;
  uint64_t first_sample = 0;
  uint8_t frame_count = 0;
  uint8_t payload[4096];
  size_t payload_len = 0;
  pbl_test_assert(audio_companion_spool_peek_batch(1 << 20, DATA_HEADER_SIZE, &first_seq,
                                                   &first_sample, &frame_count, payload,
                                                   sizeof(payload), &payload_len));
  pbl_test_assert_eq(frame_count, 20);
  prv_flip_payload(prv_ext_record(0, 7));
  audio_companion_spool_mark_sent_through(first_seq + frame_count - 1);

  AudioCompanionSpoolStats stats = prv_stats();
  pbl_test_assert_eq(stats.frames_pending_send, 0);
  pbl_test_assert_eq(stats.dropped_overflow_frames, 0);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());

  // Frames pushed after it, into the same chunk, still go out.
  prv_push_range(20, 5);
  pbl_test_assert_eq(prv_drain_all(), 5);
  prv_assert_delivered(0, 20, 5);
}

// A batch that empties the spool leaves the drain on the tail, so frames pushed next are sent.
PBL_TEST(audio_companion_spool, a_batch_that_empties_the_spool_keeps_draining_new_frames) {
  prv_push_range(0, 10);
  pbl_test_assert_eq(prv_drain_all(), 10);
  prv_push_range(10, 3);
  pbl_test_assert_eq(prv_stats().frames_pending_send, 3);
  pbl_test_assert_eq(prv_drain_all(), 3);
  prv_assert_delivered(0, 10, 3);
}

// ---- Both microphones in one frame ----

#define FIRST_LEN  (25)
#define SECOND_LEN (25)

static void prv_push_both(uint32_t first_seq, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t seq = first_seq + i;
    uint8_t payload[FIRST_LEN + SECOND_LEN];
    memset(payload, (uint8_t)seq, FIRST_LEN);
    memset(payload + FIRST_LEN, (uint8_t)~seq, SECOND_LEN);
    pbl_test_assert(audio_companion_spool_push_both(seq, prv_sample_index(seq), payload, FIRST_LEN,
                                                    sizeof(payload)));
  }
}

//! Drains everything, checking each frame's bytes, into s_delivered; how many carried both.
static uint32_t prv_drain_both(uint32_t *out_frames) {
  uint32_t n = 0;
  uint32_t with_second = 0;
  uint8_t payload[4096];
  uint32_t first_seq;
  uint64_t first_sample;
  uint8_t frames;
  size_t length;
  while (audio_companion_spool_peek_batch(1 << 20, DATA_HEADER_SIZE, &first_seq, &first_sample,
                                          &frames, payload, sizeof(payload), &length)) {
    pbl_test_assert(first_sample == prv_sample_index(first_seq));
    size_t at = 0;
    for (uint8_t i = 0; i < frames; i++) {
      const uint32_t seq = first_seq + i;
      uint16_t len;
      memcpy(&len, &payload[at], sizeof(len));
      at += sizeof(len);
      pbl_test_assert(len == FIRST_LEN || len == FIRST_LEN + SECOND_LEN);
      for (uint16_t b = 0; b < len; b++) {
        pbl_test_assert_eq(payload[at + b], (uint8_t)(b < FIRST_LEN ? seq : ~seq));
      }
      at += len;
      with_second += (len > FIRST_LEN);
      s_delivered[n++] = seq;
    }
    pbl_test_assert_eq(at, length);
    audio_companion_spool_mark_sent_through(first_seq + frames - 1);
  }
  *out_frames = n;
  return with_second;
}

PBL_TEST(audio_companion_spool, dropping_the_second_microphone_keeps_every_frame_of_the_first) {
  prv_attach();
  const uint32_t frames = 6 * EXT_FRAMES_PER_CHUNK + 10; // the seventh chunk is being written
  prv_push_both(0, frames);
  pbl_test_assert_eq(audio_companion_spool_second_chunks(), 6);

  // One chunk at a time, and only it: the newer ones keep both.
  pbl_test_assert(audio_companion_spool_drop_second());
  pbl_test_assert_eq(audio_companion_spool_second_chunks(), 5);
  uint32_t delivered;
  pbl_test_assert_eq(prv_drain_both(&delivered), frames - EXT_FRAMES_PER_CHUNK);
  pbl_test_assert_eq(delivered, frames);
  audio_companion_spool_rewind_unsent();

  while (audio_companion_spool_drop_second()) {
  }
  pbl_test_assert_eq(audio_companion_spool_second_chunks(), 0);
  // Closed up: six chunks of both are four of the first, and the one being written.
  pbl_test_assert_eq(prv_stats().current_bytes, 5 * EXT_CHUNK_BYTES);
  pbl_test_assert_eq(prv_stats().frames_queued, frames);
  pbl_test_assert_eq(prv_drain_both(&delivered), 10);
  pbl_test_assert_eq(delivered, frames);
  prv_assert_delivered(0, 0, frames);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());
  pbl_test_assert_eq(prv_stats().check_failures, 0);

  audio_companion_spool_trim_through(frames - 1);
  pbl_test_assert_eq(prv_stats().frames_queued, 0);
}

PBL_TEST(audio_companion_spool, dropping_the_second_microphone_keeps_the_place_reached) {
  // Wherever sending and confirming had got to: chunk starts, middles, ends, and all sent.
  const uint32_t frames = 4 * EXT_FRAMES_PER_CHUNK + 20;
  const uint32_t places[] = {
    0,
    1,
    EXT_FRAMES_PER_CHUNK / 2,
    EXT_FRAMES_PER_CHUNK - 1,
    EXT_FRAMES_PER_CHUNK,
    EXT_FRAMES_PER_CHUNK + 1,
    2 * EXT_FRAMES_PER_CHUNK + 300,
    4 * EXT_FRAMES_PER_CHUNK,
    frames
  };
  const size_t count = sizeof(places) / sizeof(places[0]);
  for (size_t s = 0; s < count; s++) {
    for (size_t t = 0; t <= s; t++) {
      for (int drops = 1; drops <= 4; drops++) {
        audio_companion_spool_init();
        prv_attach();
        prv_push_both(0, frames);
        const uint32_t sent = places[s];
        const uint32_t confirmed = places[t];
        if (sent > 0) {
          audio_companion_spool_mark_sent_through(sent - 1);
        }
        if (confirmed > 0) {
          audio_companion_spool_trim_through(confirmed - 1);
        }
        for (int d = 0; d < drops; d++) {
          audio_companion_spool_drop_second();
        }
        pbl_test_assert_eq(prv_stats().frames_queued, frames - confirmed);
        pbl_test_assert_eq(prv_stats().frames_pending_send, frames - sent);

        // More arrives, then what is unsent goes out once, and a reconnect resends the unconfirmed.
        prv_push_both(frames, 30);
        uint32_t delivered;
        prv_drain_both(&delivered);
        pbl_test_assert_eq(delivered, frames + 30 - sent);
        prv_assert_delivered(0, sent, delivered);
        audio_companion_spool_rewind_unsent();
        prv_drain_both(&delivered);
        pbl_test_assert_eq(delivered, frames + 30 - confirmed);
        prv_assert_delivered(0, confirmed, delivered);
        audio_companion_spool_trim_through(frames + 29);
        pbl_test_assert_eq(prv_stats().frames_queued, 0);
        pbl_test_assert_eq(prv_stats().dropped_overflow_frames, 0);
        pbl_test_assert(!audio_companion_spool_has_pending_gap());
      }
    }
  }
}

PBL_TEST(audio_companion_spool, dropping_the_second_microphone_between_a_batch_and_its_sending) {
  prv_attach();
  prv_push_both(0, 2 * EXT_FRAMES_PER_CHUNK);
  uint8_t payload[1024];
  uint32_t first_seq;
  uint64_t first_sample;
  uint8_t frames;
  size_t length;
  pbl_test_assert(audio_companion_spool_peek_batch(sizeof(payload), DATA_HEADER_SIZE, &first_seq,
                                                   &first_sample, &frames, payload, sizeof(payload),
                                                   &length));
  pbl_test_assert(audio_companion_spool_drop_second());
  audio_companion_spool_mark_sent_through(first_seq + frames - 1);
  uint32_t delivered;
  prv_drain_both(&delivered);
  pbl_test_assert_eq(delivered, 2 * EXT_FRAMES_PER_CHUNK - frames);
  prv_assert_delivered(0, frames, delivered);
}

PBL_TEST(audio_companion_spool, a_bad_record_while_dropping_the_second_microphone_is_a_gap) {
  prv_attach();
  prv_push_both(0, 3 * EXT_FRAMES_PER_CHUNK);
  prv_flip_payload(prv_ext_record(1, 100));
  while (audio_companion_spool_drop_second()) {
  }
  prv_assert_gap(EXT_FRAMES_PER_CHUNK + 100, EXT_FRAMES_PER_CHUNK - 100);
  pbl_test_assert(!audio_companion_spool_has_pending_gap());
  uint32_t delivered;
  prv_drain_both(&delivered);
  pbl_test_assert_eq(delivered, 2 * EXT_FRAMES_PER_CHUNK + 100);
  prv_assert_delivered(0, 0, EXT_FRAMES_PER_CHUNK + 100);
  prv_assert_delivered(EXT_FRAMES_PER_CHUNK + 100, 2 * EXT_FRAMES_PER_CHUNK, EXT_FRAMES_PER_CHUNK);
  pbl_test_assert_eq(prv_stats().check_failures, 1);
}

PBL_TEST(audio_companion_spool, there_is_no_second_microphone_to_drop) {
  pbl_test_assert(!audio_companion_spool_drop_second());
  prv_attach();
  pbl_test_assert(!audio_companion_spool_drop_second());
  prv_push_range(0, 3 * EXT_FRAMES_PER_CHUNK);
  pbl_test_assert_eq(audio_companion_spool_second_chunks(), 0);
  pbl_test_assert(!audio_companion_spool_drop_second());
}
