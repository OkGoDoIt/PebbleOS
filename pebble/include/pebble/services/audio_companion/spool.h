/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

//! Bounded spool of encoded audio frames for the audio companion service. Frames are stored
//! packed (16-byte record header with a CRC-16 check + variable payload) in a FIFO of chunks.
//!
//! Heap backing (default): 4 KB chunks from the kernel heap. The spool grows toward
//! CONFIG_AUDIO_COMPANION_SPOOL_MAX_BYTES while kernel heap headroom allows, is always allowed to
//! reach CONFIG_AUDIO_COMPANION_SPOOL_MIN_BYTES, and drops the oldest frames (recording an
//! explicit gap) when it cannot grow or when heap pressure makes optional chunks unsafe to keep.
//!
//! External backing (audio_companion_spool_set_external_region): chunk data lives in a region the
//! service owns (PSRAM), in larger chunks; all navigation state stays in internal RAM. It grows
//! into free chunks of the region and then drops the oldest; heap pressure does not apply.
//!
//! Every record read to be sent or recycled is validated against the internal bookkeeping and its
//! check. A bad record makes the rest of its chunk untrusted: those frames are dropped, the unsent
//! ones reported as one overflow gap, and check_failures counts the event.
//!
//! Two cursors: the *drain* cursor tracks the next frame to notify to the
//! receiver; the *trim* point tracks frames released by receiver checkpoints.
//! Frames between trim and drain have been sent but not yet checkpointed and
//! are kept for resend after a reconnect (audio_companion_spool_rewind_unsent).
//! Not thread-safe; callers hold the service lock.

//! Heap chunk allocation size.
#define AUDIO_COMPANION_SPOOL_HEAP_CHUNK_BYTES (4096)
//! External chunk size. Larger than a heap chunk so the per-chunk bookkeeping kept in internal
//! RAM stays small: 24 bytes per 32 KB, 8 KB for an 11 MiB region.
#define AUDIO_COMPANION_SPOOL_EXTERNAL_CHUNK_BYTES (32768)

//! The service's region of the external RAM for the spool: everything past the
//! memory trial's ring and check block in the first 5 MiB (memory_trial.c). Eleven megabytes is
//! about an hour and a half of one microphone (~41 B per 20 ms frame with the record header) or
//! an hour of both (~66 B); skipped quiet costs nothing.
#ifndef AUDIO_COMPANION_EXTRAM_SPOOL_OFFSET
#define AUDIO_COMPANION_EXTRAM_SPOOL_OFFSET (5U * 1024U * 1024U)
#endif
#ifndef AUDIO_COMPANION_EXTRAM_SPOOL_BYTES
#define AUDIO_COMPANION_EXTRAM_SPOOL_BYTES (11U * 1024U * 1024U)
#endif

//! Gap records waiting to be notified as STREAM_GAP. Silence-suppression, overflow and pause gaps
//! interleave while the link is stalled, and minutes of held audio can carry many of them, so a
//! small table would force the lossy fold in prv_coalesce_cheapest_pair(). 48 slots cost about
//! 1.5 KB of static RAM.
#define AUDIO_COMPANION_MAX_PENDING_GAPS (48)

typedef struct {
  bool valid;
  uint32_t first_missing_sequence;
  uint32_t missing_frame_count;
  uint64_t first_missing_sample_index;
  uint8_t reason;
} AudioCompanionSpoolPendingGap;

//! What each stored frame takes besides its audio.
#define AUDIO_COMPANION_SPOOL_RECORD_HEADER_BYTES (16U)

typedef struct {
  uint32_t pushed_frames;
  uint32_t dropped_overflow_frames;
  uint32_t gap_records;
  //! Present frames a full pending-gap table forced into a neighbouring record's range, plus
  //! frames whose reason such a fold changed. Nonzero means reported gap ranges are wider than
  //! the truth, so it is worth seeing rather than degrading silently.
  uint32_t gap_coalesced_frames;
  uint32_t frames_queued;       //!< frames currently held (trim point .. newest)
  uint32_t frames_pending_send; //!< frames at/after the drain cursor
  uint32_t current_bytes;       //!< currently allocated chunk bytes
  uint32_t high_water_bytes;
  //! Most the spool may hold in its current backing: the configured ceiling on the heap, or
  //! whole chunks of the external region.
  uint32_t capacity_bytes;
  uint32_t check_failures; //!< chunks found corrupt since init; not cleared by reset
  bool external;           //!< chunk data is in the external region
} AudioCompanionSpoolStats;

void audio_companion_spool_init(void);
//! Frees all chunks, clears all state, and detaches any external region.
void audio_companion_spool_deinit(void);
//! Clears frames, cursors, pending gaps, and counters (except check_failures); keeps no heap
//! chunks. An attached external region stays attached.
void audio_companion_spool_reset(void);

//! Keep chunk data in [base, base + bytes), or go back to the kernel heap with NULL/0. Frames on
//! the heap move to the region with it, sent and unsent alike; what the region holds never moves,
//! so going back is allowed only while no frames are queued. Pending gaps and counters are left as
//! they are. Attaching needs room for two external chunks and one kernel-heap allocation
//! for the bookkeeping. Returns false, changing nothing, when refused.
bool audio_companion_spool_set_external_region(void *base, size_t bytes);
bool audio_companion_spool_uses_external_region(void);

//! Append one encoded frame. On overflow the oldest chunk is dropped and each
//! contiguous run of lost sequences becomes (or extends) a pending gap record.
//! Returns false only if the frame could not be stored at all (allocation
//! failure below the floor).
bool audio_companion_spool_push(uint32_t sequence, uint64_t sample_index, const uint8_t *payload,
                                uint16_t length);
//! The same for a frame of both microphones: the first's `first_length` bytes, then the second's.
bool audio_companion_spool_push_both(uint32_t sequence, uint64_t sample_index,
                                     const uint8_t *payload, uint16_t first_length,
                                     uint16_t length);

//! Chunks with the second microphone's audio in them that audio_companion_spool_drop_second()
//! could take it out of: all but the one being written.
uint32_t audio_companion_spool_second_chunks(void);
//! Take the second microphone's audio out of the oldest chunk that has any, and close up the room
//! it leaves. The first's frames all stay, sent and unsent alike. About every third call frees a
//! whole chunk. False when there was nothing to take.
bool audio_companion_spool_drop_second(void);

//! Peek a batch of frames starting at the drain cursor. Frames are emitted as
//! length-prefixed entries into payload_buf, limited so that header_size plus
//! payload stays within max_message_bytes and frame count stays within
//! AUDIO_COMPANION_MAX_FRAMES_PER_DATA_MSG. Returns false when nothing to send.
//! A corrupt record found here is dropped with the rest of its chunk (see above)
//! and the batch carries on from the next chunk.
bool audio_companion_spool_peek_batch(size_t max_message_bytes, size_t header_size,
                                      uint32_t *out_first_sequence,
                                      uint64_t *out_first_sample_index, uint8_t *out_frame_count,
                                      uint8_t *payload_buf, size_t payload_buf_size,
                                      size_t *out_payload_len);

//! Advance the drain cursor past all frames with sequence <= sequence.
void audio_companion_spool_mark_sent_through(uint32_t sequence);

//! Release frames with sequence <= sequence (receiver checkpoint). Never moves
//! past the drain cursor's last-sent frame... callers pass checkpoint values the
//! receiver derived from delivered data, which are always <= last sent.
void audio_companion_spool_trim_through(uint32_t sequence);

//! Reset the drain cursor back to the oldest retained frame (reconnect resend).
void audio_companion_spool_rewind_unsent(void);

//! Record a lost span. Merges only into a same-reason record whose range abuts it exactly, so a
//! record always describes the span it actually covers. Pending records are kept sorted by
//! sequence and taken oldest-first.
void audio_companion_spool_record_gap(uint32_t first_missing_sequence, uint32_t missing_frame_count,
                                      uint64_t first_missing_sample_index, uint8_t reason);
bool audio_companion_spool_take_pending_gap(AudioCompanionSpoolPendingGap *gap_out);
bool audio_companion_spool_has_pending_gap(void);

//! Gap records waiting to be sent.
uint32_t audio_companion_spool_pending_gap_count(void);

//! Records every frame not yet sent as overflow loss, one gap per contiguous run, for a stream
//! about to end with audio the receiver will never get. Only frames after `sent_through` when
//! `any_sent`: a rewind makes frames the receiver may already hold count as unsent again. The
//! frames stay until the caller resets the spool.
void audio_companion_spool_report_unsent_as_lost(bool any_sent, uint32_t sent_through);

//! Enforce the heap-reserve policy against already-allocated optional chunks.
//! This may drop the oldest retained audio down to the configured floor.
void audio_companion_spool_apply_pressure_policy(void);

uint32_t audio_companion_spool_frames_pending_send(void);
//! Free kernel heap as the spool's growth policy sees it. Surfaced in diagnostics so a slow
//! leak or fragmentation is visible on the watch instead of only as an eventual OOM reboot.
uint32_t audio_companion_spool_heap_free_bytes(void);

void audio_companion_spool_get_stats(AudioCompanionSpoolStats *stats_out);

#ifdef UNITTEST
//! Test seam: simulated free kernel-heap bytes used by the growth policy.
void audio_companion_spool_test_set_heap_free_bytes(uint32_t bytes);
//! Test seam: data of the index-th chunk from the oldest, or NULL.
uint8_t *audio_companion_spool_test_chunk_data(uint32_t index);
#endif
