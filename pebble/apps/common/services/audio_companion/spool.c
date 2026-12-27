/* SPDX-License-Identifier: Apache-2.0 */

#include <pbl/kernel/assert.h>
#include <pbl/kernel/compiler.h>
#include <pbl/kernel/malloc.h>
#include <pbl/logging/logging.h>
#include <pbl/util/math.h>

#include <pebble/services/audio_companion/spool.h>
#include <pebble/services/audio_companion_private.h>

#ifndef UNITTEST
#include <pbl/kernel/heap.h>
#endif

#include <stddef.h>
#include <string.h>

PBL_LOG_MODULE_DEFINE(service_audio_companion, CONFIG_SERVICE_AUDIO_COMPANION_LOG_LEVEL);

#ifndef CONFIG_AUDIO_COMPANION_SPOOL_MIN_BYTES
#define CONFIG_AUDIO_COMPANION_SPOOL_MIN_BYTES 8192
#endif
#ifndef CONFIG_AUDIO_COMPANION_SPOOL_MAX_BYTES
#define CONFIG_AUDIO_COMPANION_SPOOL_MAX_BYTES 131072
#endif
#ifndef CONFIG_AUDIO_COMPANION_SPOOL_HEAP_RESERVE_BYTES
#define CONFIG_AUDIO_COMPANION_SPOOL_HEAP_RESERVE_BYTES 32768
#endif

#define SPOOL_CHUNK_BYTES AUDIO_COMPANION_SPOOL_HEAP_CHUNK_BYTES
#define EXT_CHUNK_BYTES   AUDIO_COMPANION_SPOOL_EXTERNAL_CHUNK_BYTES
#define MAX_PENDING_GAPS  AUDIO_COMPANION_MAX_PENDING_GAPS

typedef struct PBL_PACKED {
  uint32_t sequence;
  uint64_t sample_index;
  uint8_t length;
  uint8_t first_length; //!< the first microphone's part of length; the second's follows it
  uint16_t check;       //!< CRC-16 over the fields above and the payload
} SpoolRecordHeader;

_Static_assert(sizeof(SpoolRecordHeader) == AUDIO_COMPANION_SPOOL_RECORD_HEADER_BYTES,
               "spool record header size");
_Static_assert(EXT_CHUNK_BYTES <= UINT16_MAX, "chunk offsets are 16-bit");
_Static_assert(EXT_CHUNK_BYTES / sizeof(SpoolRecordHeader) < (1U << 15),
               "chunk records are 15-bit");
_Static_assert(AUDIO_COMPANION_MAX_ENCODED_FRAME_BYTES <= UINT8_MAX, "record lengths are 8-bit");

//! Chunk bookkeeping. Always in internal RAM: a heap chunk carries it in front of its data, an
//! external chunk keeps it in an array allocated at attach, with the data in the region.
typedef struct SpoolChunk {
  struct SpoolChunk *next; //!< FIFO order (or the free list, for an unused external slot)
  uint16_t used;           //!< bytes written into the chunk's data
  uint16_t records : 15;   //!< records written
  uint16_t has_second : 1; //!< some of them carry the second microphone too
  uint32_t first_sequence;
  uint32_t last_sequence;
  uint64_t first_sample_index;
} SpoolChunk;

#define SPOOL_HEAP_CHUNK_DATA_BYTES (SPOOL_CHUNK_BYTES - sizeof(SpoolChunk))

//! A position inside a chunk, with the record just before it (valid when index > 0).
typedef struct {
  uint16_t offset;
  uint16_t index;
  uint32_t last_sequence;
  uint64_t last_sample_index;
} SpoolCursor;

static SpoolChunk *s_head;
static SpoolChunk *s_tail;
static SpoolChunk *s_drain_chunk;
static SpoolCursor s_drain;
//! Trim point; only the head chunk is ever partly trimmed.
static SpoolCursor s_trim;

static uint8_t *s_region;
static SpoolChunk *s_ext_chunks;
static uint32_t s_ext_slot_count;
static SpoolChunk *s_ext_free;

static AudioCompanionSpoolPendingGap s_pending_gaps[MAX_PENDING_GAPS];
static uint8_t s_pending_gap_count;
static uint32_t s_pushed_frames;
static uint32_t s_dropped_overflow_frames;
static uint32_t s_gap_records;
static uint32_t s_gap_coalesced_frames;
static uint32_t s_frames_queued;
static uint32_t s_frames_unsent;
static uint32_t s_current_bytes;
static uint32_t s_high_water_bytes;
static uint32_t s_check_failures;

//! Where the last peek_batch ended, so marking that batch sent need not read it back: a record
//! that changed in the external RAM between the two would be counted as unsent audio the receiver
//! already has. Any change to the chunks in between forgets it.
static struct {
  bool valid;
  uint8_t frames;
  uint32_t last_sequence;
  SpoolChunk *chunk;
  SpoolCursor cursor;
} s_peeked;

#ifdef UNITTEST
static uint32_t s_test_heap_free_bytes = UINT32_MAX;

void audio_companion_spool_test_set_heap_free_bytes(uint32_t bytes) {
  s_test_heap_free_bytes = bytes;
}

static uint32_t prv_heap_free_bytes(void) {
  return s_test_heap_free_bytes;
}
#else
static uint32_t prv_heap_free_bytes(void) {
  struct pbl_heap *heap = pbl_malloc_heap();
  const size_t size = pbl_heap_size(heap);
  return (size > pbl_heap_used(heap)) ? (uint32_t)(size - pbl_heap_used(heap)) : 0;
}
#endif

static bool prv_external(void) {
  return s_ext_chunks != NULL;
}

//! Goes by the chunk, not by where the spool is now: a move reads heap chunks while it writes
//! external ones.
static uint8_t *prv_chunk_data(const SpoolChunk *chunk) {
  if (prv_external() && chunk >= s_ext_chunks && chunk < s_ext_chunks + s_ext_slot_count) {
    return s_region + (size_t)(chunk - s_ext_chunks) * EXT_CHUNK_BYTES;
  }
  return (uint8_t *)(chunk + 1);
}

static size_t prv_chunk_capacity(void) {
  return prv_external() ? EXT_CHUNK_BYTES : SPOOL_HEAP_CHUNK_DATA_BYTES;
}

static uint32_t prv_chunk_alloc_bytes(void) {
  return prv_external() ? EXT_CHUNK_BYTES : SPOOL_CHUNK_BYTES;
}

// ---------------------------------------------------------------------------------------------
// Record integrity

//! CRC-16/CCITT-FALSE, nibble table.
static uint16_t prv_crc16(uint16_t crc, const uint8_t *data, size_t len) {
  static const uint16_t s_table[16] = {
    0x0000, 0x1021, 0x2042, 0x3063, 0x4084, 0x50a5, 0x60c6, 0x70e7,
    0x8108, 0x9129, 0xa14a, 0xb16b, 0xc18c, 0xd1ad, 0xe1ce, 0xf1ef,
  };
  for (size_t i = 0; i < len; i++) {
    crc = (uint16_t)((crc << 4) ^ s_table[((crc >> 12) ^ (data[i] >> 4)) & 0x0f]);
    crc = (uint16_t)((crc << 4) ^ s_table[((crc >> 12) ^ (data[i] & 0x0f)) & 0x0f]);
  }
  return crc;
}

static uint16_t prv_record_check(const SpoolRecordHeader *header, const uint8_t *payload) {
  const uint16_t crc =
      prv_crc16(0xffff, (const uint8_t *)header, offsetof(SpoolRecordHeader, check));
  return prv_crc16(crc, payload, header->length);
}

//! Copy the header at the cursor and validate it against the chunk's bookkeeping. Says nothing
//! about the payload; prv_record_check() covers that.
static bool prv_read_header(const SpoolChunk *chunk, const SpoolCursor *cur,
                            SpoolRecordHeader *header) {
  if (cur->index >= chunk->records ||
      (uint32_t)cur->offset + sizeof(SpoolRecordHeader) > chunk->used) {
    return false;
  }
  memcpy(header, prv_chunk_data(chunk) + cur->offset, sizeof(*header));
  if (header->length == 0 || header->length > AUDIO_COMPANION_MAX_ENCODED_FRAME_BYTES ||
      header->first_length == 0 || header->first_length > header->length) {
    return false;
  }
  const uint32_t end = (uint32_t)cur->offset + sizeof(*header) + header->length;
  const bool last = ((uint32_t)cur->index + 1 == chunk->records);
  if (last ? (end != chunk->used) : (end + sizeof(*header) > chunk->used)) {
    return false;
  }
  if (cur->index == 0) {
    if (header->sequence != chunk->first_sequence ||
        header->sample_index != chunk->first_sample_index) {
      return false;
    }
  } else if (header->sequence <= cur->last_sequence) {
    return false;
  }
  if (header->sequence > chunk->last_sequence ||
      (last && header->sequence != chunk->last_sequence)) {
    return false;
  }
  return true;
}

//! Header plus check, reading the payload in place.
static bool prv_read_record(const SpoolChunk *chunk, const SpoolCursor *cur,
                            SpoolRecordHeader *header) {
  if (!prv_read_header(chunk, cur, header)) {
    return false;
  }
  const uint8_t *payload = prv_chunk_data(chunk) + cur->offset + sizeof(*header);
  return prv_record_check(header, payload) == header->check;
}

//! Bookkeeping for a record just written at the end of `chunk`.
static void prv_note_record(SpoolChunk *chunk, const SpoolRecordHeader *header) {
  if (chunk->records == 0) {
    chunk->first_sequence = header->sequence;
    chunk->first_sample_index = header->sample_index;
  }
  chunk->last_sequence = header->sequence;
  chunk->used += sizeof(*header) + header->length;
  chunk->records++;
  if (header->first_length < header->length) {
    chunk->has_second = 1;
  }
}

static void prv_cursor_advance(SpoolCursor *cur, const SpoolRecordHeader *header) {
  cur->offset += sizeof(*header) + header->length;
  cur->index++;
  cur->last_sequence = header->sequence;
  cur->last_sample_index = header->sample_index;
}

// ---------------------------------------------------------------------------------------------
// Pending gaps

static uint32_t prv_gap_end(const AudioCompanionSpoolPendingGap *gap) {
  return gap->first_missing_sequence + gap->missing_frame_count;
}

static void prv_remove_gap(uint8_t index) {
  if ((uint8_t)(index + 1) < s_pending_gap_count) {
    memmove(&s_pending_gaps[index], &s_pending_gaps[index + 1],
            (s_pending_gap_count - index - 1) * sizeof(s_pending_gaps[0]));
  }
  s_pending_gap_count--;
  memset(&s_pending_gaps[s_pending_gap_count], 0, sizeof(s_pending_gaps[0]));
}

//! Order records by sequence and fold neighbours whose ranges touch exactly and share a reason.
//! Order matters twice: the drain notifies records oldest-sequence first, and the last-resort
//! fold below is only meaningful between sequence neighbours. Folding here is loss-free -- the
//! union of two abutting ranges is exactly the sum of their frames.
static void prv_normalize_gaps(void) {
  for (uint8_t i = 1; i < s_pending_gap_count; i++) {
    const AudioCompanionSpoolPendingGap key = s_pending_gaps[i];
    int j = (int)i - 1;
    while (j >= 0 && s_pending_gaps[j].first_missing_sequence > key.first_missing_sequence) {
      s_pending_gaps[j + 1] = s_pending_gaps[j];
      j--;
    }
    s_pending_gaps[j + 1] = key;
  }
  for (uint8_t i = 0; (uint8_t)(i + 1) < s_pending_gap_count;) {
    AudioCompanionSpoolPendingGap *a = &s_pending_gaps[i];
    const AudioCompanionSpoolPendingGap *b = &s_pending_gaps[i + 1];
    if (a->reason != b->reason || prv_gap_end(a) != b->first_missing_sequence) {
      i++;
      continue;
    }
    a->missing_frame_count += b->missing_frame_count;
    prv_remove_gap(i + 1);
  }
}

//! Extend an existing same-reason record whose range abuts the new one, in either direction and
//! in any slot. Only the newest record used to be considered, but overflow, silence and pause
//! gaps interleave, so the record a new loss continues is frequently not the newest one.
static bool prv_try_exact_merge(uint32_t first_missing_sequence, uint32_t missing_frame_count,
                                uint64_t first_missing_sample_index, uint8_t reason) {
  for (uint8_t i = 0; i < s_pending_gap_count; i++) {
    AudioCompanionSpoolPendingGap *rec = &s_pending_gaps[i];
    if (rec->reason != reason) {
      continue;
    }
    if (prv_gap_end(rec) == first_missing_sequence) {
      rec->missing_frame_count += missing_frame_count;
      return true;
    }
    if ((first_missing_sequence + missing_frame_count) == rec->first_missing_sequence) {
      rec->first_missing_sequence = first_missing_sequence;
      rec->first_missing_sample_index = first_missing_sample_index;
      rec->missing_frame_count += missing_frame_count;
      return true;
    }
  }
  return false;
}

//! Last resort when every slot already holds a distinct, non-abutting range and another one has
//! to be stored: fold the sequence-neighbour pair that misrepresents the fewest frames, freeing a
//! slot so the incoming loss still gets its own truthful range.
//!
//! A fold costs the frames between the two ranges -- they are present, but the union claims them
//! missing, and the receiver only refills a claimed range from *re-delivered* frames, so an
//! over-claim it never sees again is permanent. When the reasons differ it also costs the frames
//! whose reason changes; charging that makes mixed folds the last ones picked. Genuine loss never
//! inherits SilenceSuppressed: the phone renders silence as calm "quiet" and hides it from the
//! coverage timeline, so that direction would erase real loss instead of over-reporting it.
static void prv_coalesce_cheapest_pair(void) {
  if (s_pending_gap_count < 2) {
    return;
  }
  uint8_t best = 0;
  uint64_t best_cost = UINT64_MAX;
  for (uint8_t i = 0; (uint8_t)(i + 1) < s_pending_gap_count; i++) {
    const AudioCompanionSpoolPendingGap *a = &s_pending_gaps[i];
    const AudioCompanionSpoolPendingGap *b = &s_pending_gaps[i + 1];
    const uint32_t end_a = prv_gap_end(a);
    uint64_t cost =
        (b->first_missing_sequence > end_a) ? (uint64_t)(b->first_missing_sequence - end_a) : 0;
    if (a->reason != b->reason) {
      const bool a_is_silence = (a->reason == AudioCompanionGapReasonSilenceSuppressed);
      cost += a_is_silence ? a->missing_frame_count : b->missing_frame_count;
    }
    if (cost < best_cost) {
      best_cost = cost;
      best = i;
    }
  }

  AudioCompanionSpoolPendingGap *a = &s_pending_gaps[best];
  const AudioCompanionSpoolPendingGap *b = &s_pending_gaps[best + 1];
  const uint32_t end_a = prv_gap_end(a);
  const uint32_t end_b = prv_gap_end(b);
  if (a->reason == AudioCompanionGapReasonSilenceSuppressed &&
      b->reason != AudioCompanionGapReasonSilenceSuppressed) {
    a->reason = b->reason;
  }
  a->missing_frame_count = ((end_b > end_a) ? end_b : end_a) - a->first_missing_sequence;
  if (best_cost > 0) {
    s_gap_coalesced_frames += (uint32_t)best_cost;
    PBL_LOG_WRN("Audio companion spool: gap slots full; folded %u frames into seq %u",
                (unsigned)best_cost, (unsigned)a->first_missing_sequence);
  }
  prv_remove_gap(best + 1);
}

static void prv_merge_gap(uint32_t first_missing_sequence, uint32_t missing_frame_count,
                          uint64_t first_missing_sample_index, uint8_t reason) {
  if (missing_frame_count == 0) {
    return;
  }
  if (prv_try_exact_merge(first_missing_sequence, missing_frame_count, first_missing_sample_index,
                          reason)) {
    prv_normalize_gaps();
    return;
  }
  if (s_pending_gap_count == MAX_PENDING_GAPS) {
    prv_coalesce_cheapest_pair();
  }
  s_pending_gaps[s_pending_gap_count++] = (AudioCompanionSpoolPendingGap){
    .valid = true,
    .first_missing_sequence = first_missing_sequence,
    .missing_frame_count = missing_frame_count,
    .first_missing_sample_index = first_missing_sample_index,
    .reason = reason,
  };
  s_gap_records++;
  prv_normalize_gaps();
}

// ---------------------------------------------------------------------------------------------
// Chunks

static bool prv_chunk_is_after_drain(const SpoolChunk *chunk) {
  if (!s_drain_chunk) {
    return true;
  }
  for (const SpoolChunk *c = s_drain_chunk->next; c; c = c->next) {
    if (c == chunk) {
      return true;
    }
  }
  return false;
}

//! A record at `at` failed validation: nothing from there to the chunk's end can be trusted.
//! Accounts those records from the bookkeeping alone (never the bad bytes), reports the unsent
//! ones as one overflow gap, and truncates the chunk so every walk moves on to the next chunk.
static void prv_discard_from(SpoolChunk *chunk, const SpoolCursor *at) {
  s_peeked.valid = false;
  s_check_failures++;
  const uint16_t lost = (chunk->records > at->index) ? (chunk->records - at->index) : 0;

  // Records the drain has already passed are on the receiver and need no gap.
  const SpoolCursor *unsent_from = at;
  if (chunk == s_drain_chunk) {
    if (s_drain.index > at->index) {
      unsent_from = &s_drain;
    }
  } else if (!prv_chunk_is_after_drain(chunk)) {
    unsent_from = NULL;
  }
  uint16_t unsent_lost = 0;
  if (unsent_from && chunk->records > unsent_from->index) {
    unsent_lost = chunk->records - unsent_from->index;
  }

  uint32_t first_seq = chunk->first_sequence;
  uint64_t first_sample = chunk->first_sample_index;
  if (unsent_from && unsent_from->index > 0) {
    first_seq = unsent_from->last_sequence + 1;
    first_sample = unsent_from->last_sample_index + AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES;
  }
  if (unsent_lost > 0) {
    const uint32_t span =
        (chunk->last_sequence >= first_seq) ? (chunk->last_sequence - first_seq + 1) : unsent_lost;
    prv_merge_gap(first_seq, span, first_sample, AudioCompanionGapReasonSpoolOverflow);
    s_dropped_overflow_frames += unsent_lost;
    s_frames_unsent = (s_frames_unsent >= unsent_lost) ? (s_frames_unsent - unsent_lost) : 0;
  }
  s_frames_queued = (s_frames_queued >= lost) ? (s_frames_queued - lost) : 0;

  PBL_LOG_ERR(
      "Audio companion spool: record check failed in chunk seq %u-%u; %u frames lost,"
      " %u unsent",
      (unsigned)chunk->first_sequence, (unsigned)chunk->last_sequence, (unsigned)lost,
      (unsigned)unsent_lost);

  chunk->used = at->offset;
  chunk->records = at->index;
  if (at->index > 0) {
    chunk->last_sequence = at->last_sequence;
  }
  if (chunk == s_drain_chunk && s_drain.index > at->index) {
    s_drain = *at;
  }
}

//! Detach the oldest chunk, accounting its untrimmed frames as one overflow gap per contiguous
//! run of sequences. Returns the detached chunk (not freed) or NULL if there is none.
static SpoolChunk *prv_drop_oldest_chunk(void) {
  s_peeked.valid = false;
  SpoolChunk *chunk = s_head;
  if (!chunk) {
    return NULL;
  }

  // Walk the records being lost so each gap covers exactly the span it describes. Sequence
  // numbers are not dense across a chunk: pauses and suppressed silence consume sequence space
  // without pushing frames, so one chunk can hold several disjoint runs. Describing them as a
  // single span would claim frames that were never in this chunk and miss the ones that were,
  // so emit one record per contiguous run.
  //
  // Only records the drain cursor has NOT sent are loss. A chunk is recycled whenever the spool
  // cannot grow, and in steady state that is the head chunk holding frames already delivered to
  // the receiver and merely not yet checkpoint-trimmed. Reporting those as an overflow gap told
  // the phone it had lost audio it was holding: measured on 2026-09-09, a ~30-frame "spool
  // overflow" every 300 frames in segments where every sequence number was on the phone's
  // disk -- 10% of the day drawn as missing, none of it lost. A sent-but-unacknowledged frame
  // that really did die in transit is still caught by the receiver's own sequence check.
  const bool drain_here = (s_drain_chunk == chunk);
  SpoolCursor cur = drain_here ? s_drain : (SpoolCursor){.index = chunk->records};
  const uint16_t unsent_from = cur.index;
  uint32_t run_first_seq = 0;
  uint64_t run_first_sample = 0;
  uint32_t run_frames = 0;
  while (cur.index < chunk->records) {
    SpoolRecordHeader header;
    if (!prv_read_record(chunk, &cur, &header)) {
      prv_merge_gap(run_first_seq, run_frames, run_first_sample,
                    AudioCompanionGapReasonSpoolOverflow);
      run_frames = 0;
      prv_discard_from(chunk, &cur);
      break;
    }
    if (run_frames == 0) {
      run_first_seq = header.sequence;
      run_first_sample = header.sample_index;
    } else if (header.sequence != run_first_seq + run_frames) {
      prv_merge_gap(run_first_seq, run_frames, run_first_sample,
                    AudioCompanionGapReasonSpoolOverflow);
      run_first_seq = header.sequence;
      run_first_sample = header.sample_index;
      run_frames = 0;
    }
    run_frames++;
    prv_cursor_advance(&cur, &header);
  }
  prv_merge_gap(run_first_seq, run_frames, run_first_sample, AudioCompanionGapReasonSpoolOverflow);

  // Counts come from the bookkeeping (already reduced by any discard above).
  const uint32_t dropped = (chunk->records > s_trim.index) ? (chunk->records - s_trim.index) : 0;
  const uint32_t unsent_dropped =
      (chunk->records > unsent_from) ? (chunk->records - unsent_from) : 0;
  if (dropped > 0) {
    PBL_ASSERTN(s_frames_queued >= dropped);
    s_frames_queued -= dropped;
  }
  if (unsent_dropped > 0) {
    s_dropped_overflow_frames += unsent_dropped;
    PBL_ASSERTN(s_frames_unsent >= unsent_dropped);
    s_frames_unsent -= unsent_dropped;
  }

  s_head = chunk->next;
  s_trim = (SpoolCursor){0};
  if (!s_head) {
    s_tail = NULL;
  }
  if (s_drain_chunk == chunk) {
    s_drain_chunk = s_head;
    s_drain = (SpoolCursor){0};
  }
  return chunk;
}

static void prv_append_chunk(SpoolChunk *chunk) {
  chunk->next = NULL;
  chunk->used = 0;
  chunk->records = 0;
  chunk->has_second = 0;
  if (s_tail) {
    s_tail->next = chunk;
  } else {
    s_head = chunk;
  }
  s_tail = chunk;
  if (!s_drain_chunk) {
    s_drain_chunk = chunk;
    s_drain = (SpoolCursor){0};
  }
}

//! Return a detached chunk's memory: to the heap, or to the external free list.
static void prv_free_chunk(SpoolChunk *chunk) {
  if (prv_external()) {
    chunk->next = s_ext_free;
    s_ext_free = chunk;
  } else {
    pbl_free(chunk);
  }
  const uint32_t bytes = prv_chunk_alloc_bytes();
  PBL_ASSERTN(s_current_bytes >= bytes);
  s_current_bytes -= bytes;
}

static SpoolChunk *prv_alloc_chunk(void) {
  SpoolChunk *chunk;
  if (prv_external()) {
    chunk = s_ext_free;
    if (chunk) {
      s_ext_free = chunk->next;
    }
  } else {
    chunk = pbl_malloc(SPOOL_CHUNK_BYTES);
  }
  if (chunk) {
    s_current_bytes += prv_chunk_alloc_bytes();
    if (s_current_bytes > s_high_water_bytes) {
      s_high_water_bytes = s_current_bytes;
    }
  }
  return chunk;
}

static bool prv_release_oldest_chunk(void) {
  SpoolChunk *released = prv_drop_oldest_chunk();
  if (!released) {
    return false;
  }
  prv_free_chunk(released);
  return true;
}

//! Frees every chunk and the cursors into them; counters are the caller's business.
static void prv_release_all_chunks(void) {
  s_peeked.valid = false;
  SpoolChunk *chunk = s_head;
  while (chunk) {
    SpoolChunk *next = chunk->next;
    prv_free_chunk(chunk);
    chunk = next;
  }
  s_head = NULL;
  s_tail = NULL;
  s_drain_chunk = NULL;
  s_drain = (SpoolCursor){0};
  s_trim = (SpoolCursor){0};
  s_current_bytes = 0;
}

static bool prv_has_optional_chunk(void) {
  return s_current_bytes > CONFIG_AUDIO_COMPANION_SPOOL_MIN_BYTES;
}

void audio_companion_spool_apply_pressure_policy(void) {
  if (prv_external()) {
    return;
  }
  while (prv_has_optional_chunk() &&
         prv_heap_free_bytes() < CONFIG_AUDIO_COMPANION_SPOOL_HEAP_RESERVE_BYTES) {
    if (!prv_release_oldest_chunk()) {
      break;
    }
  }
}

//! Get a chunk with room for a new record: grow if policy allows, otherwise
//! recycle the oldest chunk (recording an overflow gap).
static SpoolChunk *prv_get_writable_tail(size_t needed_bytes) {
  if (s_tail && (prv_chunk_capacity() - s_tail->used) >= needed_bytes) {
    return s_tail;
  }

  bool may_grow;
  if (prv_external()) {
    may_grow = (s_ext_free != NULL);
  } else {
    const bool below_ceiling =
        (s_current_bytes + SPOOL_CHUNK_BYTES) <= CONFIG_AUDIO_COMPANION_SPOOL_MAX_BYTES;
    const bool below_floor =
        (s_current_bytes + SPOOL_CHUNK_BYTES) <= CONFIG_AUDIO_COMPANION_SPOOL_MIN_BYTES;
    const bool heap_headroom =
        prv_heap_free_bytes() >=
        (CONFIG_AUDIO_COMPANION_SPOOL_HEAP_RESERVE_BYTES + SPOOL_CHUNK_BYTES);
    may_grow = below_ceiling && (below_floor || heap_headroom);
  }
  if (may_grow) {
    SpoolChunk *chunk = prv_alloc_chunk();
    if (chunk) {
      prv_append_chunk(chunk);
      return chunk;
    }
  }

  // Cannot grow: recycle the oldest chunk in place (drop-oldest policy).
  SpoolChunk *recycled = prv_drop_oldest_chunk();
  if (!recycled) {
    return NULL;
  }
  prv_append_chunk(recycled);
  return recycled;
}

// ---------------------------------------------------------------------------------------------
// Public API

static void prv_detach(void) {
  prv_release_all_chunks();
  if (s_ext_chunks) {
    pbl_free(s_ext_chunks);
  }
  s_ext_chunks = NULL;
  s_ext_free = NULL;
  s_ext_slot_count = 0;
  s_region = NULL;
}

void audio_companion_spool_init(void) {
  prv_detach();
  audio_companion_spool_reset();
  s_check_failures = 0;
}

void audio_companion_spool_deinit(void) {
  audio_companion_spool_reset();
  prv_detach();
}

void audio_companion_spool_reset(void) {
  prv_release_all_chunks();
  memset(s_pending_gaps, 0, sizeof(s_pending_gaps));
  s_pending_gap_count = 0;
  s_pushed_frames = 0;
  s_dropped_overflow_frames = 0;
  s_gap_records = 0;
  s_gap_coalesced_frames = 0;
  s_frames_queued = 0;
  s_frames_unsent = 0;
  s_high_water_bytes = 0;
}

//! Frames copied out of the heap chunks into external ones that are not in use yet.
typedef struct {
  SpoolChunk *drain_chunk;
  SpoolCursor drain;
  uint32_t chunks;
} SpoolMove;

//! Copy every retained record into `region`, packed from its start, and find the drain cursor's
//! place there. The heap chunks stay in use, so a refusal changes nothing. A record that fails its
//! check is discarded and reported as it would be by any other walk.
static bool prv_copy_to_region(SpoolChunk *chunks, uint32_t slots, uint8_t *region,
                               SpoolMove *move) {
  uint32_t copied = 0;
  uint32_t slot = 0;
  SpoolCursor end = {0};
  SpoolCursor cur = s_trim;
  for (SpoolChunk *from = s_head; from; from = from->next, cur = (SpoolCursor){0}) {
    while (cur.index < from->records) {
      SpoolRecordHeader header;
      if (!prv_read_record(from, &cur, &header)) {
        prv_discard_from(from, &cur);
        break;
      }
      const size_t bytes = sizeof(header) + header.length;
      if (chunks[slot].used + bytes > EXT_CHUNK_BYTES) {
        if (++slot == slots) {
          return false;
        }
        end = (SpoolCursor){0};
      }
      SpoolChunk *to = &chunks[slot];
      if (!move->drain_chunk && copied == s_frames_queued - s_frames_unsent) {
        move->drain_chunk = to;
        move->drain = end;
      }
      memcpy(region + (size_t)slot * EXT_CHUNK_BYTES + to->used, prv_chunk_data(from) + cur.offset,
             bytes);
      prv_note_record(to, &header);
      copied++;
      prv_cursor_advance(&end, &header);
      prv_cursor_advance(&cur, &header);
    }
  }
  if (copied == 0) {
    return true;
  }
  if (!move->drain_chunk) { // everything has been sent
    move->drain_chunk = &chunks[slot];
    move->drain = end;
  }
  move->chunks = slot + 1;
  return true;
}

bool audio_companion_spool_set_external_region(void *base, size_t bytes) {
  if (s_frames_queued != 0 && (prv_external() || !base || bytes == 0)) {
    return false;
  }
  if (!base || bytes == 0) {
    prv_detach();
    return true;
  }
  const size_t slots = bytes / EXT_CHUNK_BYTES;
  if (slots < 2 || slots > UINT16_MAX) {
    return false;
  }
  SpoolChunk *chunks = pbl_malloc(slots * sizeof(SpoolChunk));
  if (!chunks) {
    PBL_LOG_WRN("Audio companion spool: no heap for %u external chunks", (unsigned)slots);
    return false;
  }
  for (size_t i = 0; i < slots; i++) {
    chunks[i] = (SpoolChunk){.next = (i + 1 < slots) ? &chunks[i + 1] : NULL};
  }
  SpoolMove move = {0};
  if (s_frames_queued != 0 && !prv_copy_to_region(chunks, slots, base, &move)) {
    pbl_free(chunks);
    return false;
  }
  prv_detach();
  s_ext_chunks = chunks;
  s_ext_slot_count = slots;
  s_region = base;
  s_ext_free = (move.chunks < slots) ? &chunks[move.chunks] : NULL;
  if (move.chunks > 0) {
    s_head = &chunks[0];
    s_tail = &chunks[move.chunks - 1];
    s_tail->next = NULL;
    s_drain_chunk = move.drain_chunk;
    s_drain = move.drain;
    s_current_bytes = move.chunks * EXT_CHUNK_BYTES;
    s_high_water_bytes = PBL_MAX(s_high_water_bytes, s_current_bytes);
  }
  PBL_LOG_DBG("Audio companion spool: external region of %u chunks, %u frames moved",
              (unsigned)slots, (unsigned)s_frames_queued);
  return true;
}

bool audio_companion_spool_uses_external_region(void) {
  return prv_external();
}

bool audio_companion_spool_push(uint32_t sequence, uint64_t sample_index, const uint8_t *payload,
                                uint16_t length) {
  return audio_companion_spool_push_both(sequence, sample_index, payload, length, length);
}

bool audio_companion_spool_push_both(uint32_t sequence, uint64_t sample_index,
                                     const uint8_t *payload, uint16_t first_length,
                                     uint16_t length) {
  PBL_ASSERTN(payload != NULL);
  PBL_ASSERTN(first_length > 0 && first_length <= length);
  PBL_ASSERTN(length > 0 && length <= AUDIO_COMPANION_MAX_ENCODED_FRAME_BYTES);
  audio_companion_spool_apply_pressure_policy();

  const size_t needed = sizeof(SpoolRecordHeader) + length;
  SpoolChunk *chunk = prv_get_writable_tail(needed);
  if (!chunk) {
    prv_merge_gap(sequence, 1, sample_index, AudioCompanionGapReasonSpoolOverflow);
    s_dropped_overflow_frames++;
    return false;
  }

  SpoolRecordHeader header = {
    .sequence = sequence,
    .sample_index = sample_index,
    .length = (uint8_t)length,
    .first_length = (uint8_t)first_length,
  };
  header.check = prv_record_check(&header, payload);
  uint8_t *dst = prv_chunk_data(chunk) + chunk->used;
  memcpy(dst, &header, sizeof(header));
  memcpy(dst + sizeof(header), payload, length);
  prv_note_record(chunk, &header);
  s_pushed_frames++;
  s_frames_queued++;
  s_frames_unsent++;
  return true;
}

uint32_t audio_companion_spool_second_chunks(void) {
  uint32_t count = 0;
  for (const SpoolChunk *chunk = s_head; chunk && chunk != s_tail; chunk = chunk->next) {
    count += chunk->has_second;
  }
  return count;
}

bool audio_companion_spool_drop_second(void) {
  SpoolChunk *before = NULL;
  SpoolChunk *chunk = s_head;
  while (chunk && chunk != s_tail && !chunk->has_second) {
    before = chunk;
    chunk = chunk->next;
  }
  if (!chunk || chunk == s_tail || !prv_external()) {
    return false;
  }
  s_peeked.valid = false;

  // Every record is copied to its new place through `record`, shorter or as it was, so what is
  // written never reaches what is still to be read. `chunk` keeps its old bookkeeping until the
  // end, which is what a bad record is reported by; `packed` is what it will be.
  SpoolChunk packed = {.next = chunk->next};
  SpoolChunk *to = &packed;
  SpoolCursor end = {0};
  if (before) {
    to = before;
    end = (SpoolCursor){
      .offset = before->used,
      .index = before->records,
      .last_sequence = before->last_sequence,
      // Sequences and samples count the same time.
      .last_sample_index =
          before->first_sample_index + (uint64_t)(before->last_sequence - before->first_sequence) *
                                           AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES,
    };
  }
  const bool drain_here = (s_drain_chunk == chunk);
  bool drain_moved = false;
  SpoolChunk *drain_to = NULL;
  SpoolCursor drain = {0};
  // What the receiver has confirmed goes too.
  SpoolCursor cur = (chunk == s_head) ? s_trim : (SpoolCursor){0};
  while (cur.index < chunk->records) {
    SpoolRecordHeader header;
    if (!prv_read_record(chunk, &cur, &header)) {
      prv_discard_from(chunk, &cur); // ends the chunk here
      break;
    }
    uint8_t record[sizeof(header) + AUDIO_COMPANION_MAX_ENCODED_FRAME_BYTES];
    memcpy(record + sizeof(header), prv_chunk_data(chunk) + cur.offset + sizeof(header),
           header.first_length);
    SpoolRecordHeader first = header;
    first.length = header.first_length;
    first.check = prv_record_check(&first, record + sizeof(first));
    memcpy(record, &first, sizeof(first));
    const size_t bytes = sizeof(first) + first.length;

    if (to != &packed && to->used + bytes > EXT_CHUNK_BYTES) {
      to = &packed;
      end = (SpoolCursor){0};
    }
    if (drain_here && !drain_moved && cur.index >= s_drain.index) {
      drain_moved = true;
      drain_to = to;
      drain = end;
    }
    memcpy(prv_chunk_data(to == &packed ? chunk : to) + to->used, record, bytes);
    prv_note_record(to, &first);
    prv_cursor_advance(&end, &first);
    prv_cursor_advance(&cur, &header);
  }
  if (drain_here && !drain_moved) { // all of it has been sent
    drain_to = to;
    drain = end;
  }
  if (chunk == s_head) {
    s_trim = (SpoolCursor){0};
  }

  *chunk = packed;
  if (drain_here) {
    s_drain_chunk = (drain_to == &packed) ? chunk : drain_to;
    s_drain = drain;
  }
  if (chunk->records == 0) {
    if (before) {
      before->next = chunk->next;
    } else {
      s_head = chunk->next;
    }
    if (s_drain_chunk == chunk) {
      s_drain_chunk = chunk->next;
      s_drain = (SpoolCursor){0};
    }
    prv_free_chunk(chunk);
  }
  return true;
}

bool audio_companion_spool_peek_batch(size_t max_message_bytes, size_t header_size,
                                      uint32_t *out_first_sequence,
                                      uint64_t *out_first_sample_index, uint8_t *out_frame_count,
                                      uint8_t *payload_buf, size_t payload_buf_size,
                                      size_t *out_payload_len) {
  if (!out_first_sequence || !out_first_sample_index || !out_frame_count || !payload_buf ||
      !out_payload_len) {
    return false;
  }

  SpoolChunk *chunk = s_drain_chunk;
  SpoolCursor cur = s_drain;
  size_t payload_len = 0;
  uint8_t frame_count = 0;
  // Just past the batch's last record. Not where the walk stopped: that can be past the tail.
  SpoolChunk *end_chunk = NULL;
  SpoolCursor end_cur = {0};

  while (chunk) {
    if (cur.index >= chunk->records) {
      chunk = chunk->next;
      cur = (SpoolCursor){0};
      continue;
    }
    SpoolRecordHeader header;
    if (!prv_read_header(chunk, &cur, &header)) {
      prv_discard_from(chunk, &cur);
      continue;
    }
    const size_t entry_bytes = sizeof(uint16_t) + header.length;
    if (frame_count == AUDIO_COMPANION_MAX_FRAMES_PER_DATA_MSG ||
        (header_size + payload_len + entry_bytes) > max_message_bytes ||
        (payload_len + entry_bytes) > payload_buf_size) {
      break;
    }
    if (frame_count > 0 && header.sequence != *out_first_sequence + frame_count) {
      break; // batches must stay sequence-contiguous
    }
    // Read the payload once, straight into the batch, and check it there.
    uint8_t *entry_payload = &payload_buf[payload_len + sizeof(uint16_t)];
    memcpy(entry_payload, prv_chunk_data(chunk) + cur.offset + sizeof(header), header.length);
    if (prv_record_check(&header, entry_payload) != header.check) {
      prv_discard_from(chunk, &cur);
      continue;
    }
    const uint16_t length = header.length;
    memcpy(&payload_buf[payload_len], &length, sizeof(length));
    payload_len += entry_bytes;
    if (frame_count == 0) {
      *out_first_sequence = header.sequence;
      *out_first_sample_index = header.sample_index;
    }
    frame_count++;
    prv_cursor_advance(&cur, &header);
    end_chunk = chunk;
    end_cur = cur;
  }

  if (frame_count == 0) {
    return false;
  }
  *out_frame_count = frame_count;
  *out_payload_len = payload_len;
  s_peeked.valid = true;
  s_peeked.frames = frame_count;
  s_peeked.last_sequence = *out_first_sequence + frame_count - 1;
  s_peeked.chunk = end_chunk;
  s_peeked.cursor = end_cur;
  return true;
}

void audio_companion_spool_mark_sent_through(uint32_t sequence) {
  if (s_peeked.valid && s_peeked.last_sequence == sequence) {
    // Exactly the batch just peeked: move past it without reading it again.
    s_peeked.valid = false;
    s_drain_chunk = s_peeked.chunk;
    s_drain = s_peeked.cursor;
    PBL_ASSERTN(s_frames_unsent >= s_peeked.frames);
    s_frames_unsent -= s_peeked.frames;
    return;
  }
  s_peeked.valid = false;
  while (s_drain_chunk) {
    if (s_drain.index >= s_drain_chunk->records) {
      if (!s_drain_chunk->next) {
        break;
      }
      s_drain_chunk = s_drain_chunk->next;
      s_drain = (SpoolCursor){0};
      continue;
    }
    const SpoolCursor at = s_drain;
    SpoolRecordHeader header;
    if (!prv_read_record(s_drain_chunk, &at, &header)) {
      prv_discard_from(s_drain_chunk, &at);
      continue;
    }
    if (header.sequence > sequence) {
      break;
    }
    prv_cursor_advance(&s_drain, &header);
    PBL_ASSERTN(s_frames_unsent > 0);
    s_frames_unsent--;
  }
}

void audio_companion_spool_trim_through(uint32_t sequence) {
  s_peeked.valid = false;
  while (s_head) {
    SpoolChunk *chunk = s_head;
    if (s_trim.index >= chunk->records) {
      if (chunk == s_tail) {
        // Fully consumed tail: reuse its space once the drain cursor is done too.
        if (s_drain_chunk == chunk && s_drain.index >= chunk->records) {
          chunk->used = 0;
          chunk->records = 0;
          chunk->has_second = 0;
          s_trim = (SpoolCursor){0};
          s_drain = (SpoolCursor){0};
        }
        break;
      }
      s_head = chunk->next;
      s_trim = (SpoolCursor){0};
      if (s_drain_chunk == chunk) {
        s_drain_chunk = s_head;
        s_drain = (SpoolCursor){0};
      }
      prv_free_chunk(chunk);
      continue;
    }
    const SpoolCursor at = s_trim;
    SpoolRecordHeader header;
    if (!prv_read_record(chunk, &at, &header)) {
      prv_discard_from(chunk, &at);
      continue;
    }
    if (header.sequence > sequence) {
      break;
    }
    // Keep the drain cursor at or ahead of the trim point.
    if (s_drain_chunk == chunk && s_drain.index <= s_trim.index) {
      s_drain = s_trim;
      prv_cursor_advance(&s_drain, &header);
      PBL_ASSERTN(s_frames_unsent > 0);
      s_frames_unsent--;
    }
    prv_cursor_advance(&s_trim, &header);
    PBL_ASSERTN(s_frames_queued > 0);
    s_frames_queued--;
  }
}

void audio_companion_spool_rewind_unsent(void) {
  s_peeked.valid = false;
  s_drain_chunk = s_head;
  s_drain = s_trim;
  s_frames_unsent = s_frames_queued;
}

void audio_companion_spool_record_gap(uint32_t first_missing_sequence, uint32_t missing_frame_count,
                                      uint64_t first_missing_sample_index, uint8_t reason) {
  prv_merge_gap(first_missing_sequence, missing_frame_count, first_missing_sample_index, reason);
}

bool audio_companion_spool_take_pending_gap(AudioCompanionSpoolPendingGap *gap_out) {
  if (!gap_out || s_pending_gap_count == 0) {
    return false;
  }
  *gap_out = s_pending_gaps[0];
  if (s_pending_gap_count > 1) {
    memmove(&s_pending_gaps[0], &s_pending_gaps[1],
            (s_pending_gap_count - 1) * sizeof(s_pending_gaps[0]));
  }
  s_pending_gap_count--;
  memset(&s_pending_gaps[s_pending_gap_count], 0, sizeof(s_pending_gaps[0]));
  return true;
}

bool audio_companion_spool_has_pending_gap(void) {
  return s_pending_gap_count > 0;
}

uint32_t audio_companion_spool_pending_gap_count(void) {
  return s_pending_gap_count;
}

void audio_companion_spool_report_unsent_as_lost(bool any_sent, uint32_t sent_through) {
  SpoolChunk *chunk = s_drain_chunk;
  SpoolCursor cur = s_drain;
  uint32_t run_first_seq = 0;
  uint64_t run_first_sample = 0;
  uint32_t run_frames = 0;
  while (chunk) {
    if (cur.index >= chunk->records) {
      chunk = chunk->next;
      cur = (SpoolCursor){0};
      continue;
    }
    SpoolRecordHeader header;
    if (!prv_read_header(chunk, &cur, &header)) {
      // The rest of this chunk cannot be walked; its bookkeeping reports it.
      prv_merge_gap(run_first_seq, run_frames, run_first_sample,
                    AudioCompanionGapReasonSpoolOverflow);
      run_frames = 0;
      prv_discard_from(chunk, &cur);
      continue;
    }
    if (any_sent && header.sequence <= sent_through) {
      prv_cursor_advance(&cur, &header); // may already be on the receiver
      continue;
    }
    if (run_frames > 0 && header.sequence != run_first_seq + run_frames) {
      prv_merge_gap(run_first_seq, run_frames, run_first_sample,
                    AudioCompanionGapReasonSpoolOverflow);
      run_frames = 0;
    }
    if (run_frames == 0) {
      run_first_seq = header.sequence;
      run_first_sample = header.sample_index;
    }
    run_frames++;
    s_dropped_overflow_frames++;
    prv_cursor_advance(&cur, &header);
  }
  prv_merge_gap(run_first_seq, run_frames, run_first_sample, AudioCompanionGapReasonSpoolOverflow);
}

uint32_t audio_companion_spool_frames_pending_send(void) {
  return s_frames_unsent;
}

uint32_t audio_companion_spool_heap_free_bytes(void) {
  return prv_heap_free_bytes();
}

void audio_companion_spool_get_stats(AudioCompanionSpoolStats *stats_out) {
  if (!stats_out) {
    return;
  }
  *stats_out = (AudioCompanionSpoolStats){
    .pushed_frames = s_pushed_frames,
    .dropped_overflow_frames = s_dropped_overflow_frames,
    .gap_records = s_gap_records,
    .gap_coalesced_frames = s_gap_coalesced_frames,
    .frames_queued = s_frames_queued,
    .frames_pending_send = s_frames_unsent,
    .current_bytes = s_current_bytes,
    .high_water_bytes = s_high_water_bytes,
    .capacity_bytes = prv_external() ? s_ext_slot_count * EXT_CHUNK_BYTES
                                     : CONFIG_AUDIO_COMPANION_SPOOL_MAX_BYTES,
    .check_failures = s_check_failures,
    .external = prv_external(),
  };
}

#ifdef UNITTEST
uint8_t *audio_companion_spool_test_chunk_data(uint32_t index) {
  SpoolChunk *chunk = s_head;
  while (chunk && index > 0) {
    chunk = chunk->next;
    index--;
  }
  return chunk ? prv_chunk_data(chunk) : NULL;
}
#endif
