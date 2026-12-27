/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <pebble/services/audio_companion_private.h>

//! Two-microphone test: records both microphones at once, uncompressed, so ways of combining them
//! can be compared on the same sound (PROTOCOL.md 4.9). The receiver asks for a clip of up to
//! DUAL_MIC_TEST_MAX_SECONDS, which is kept in the external RAM, and then reads it out.
//!
//! The recording is not involved: the test takes the microphone from it the way an app does, so
//! the recording carries an ordinary mic-conflict gap for the clip and resumes by itself. The
//! watch shows its microphone banner while a clip is recorded.
//!
//! Everything runs on the system work queue except the microphone being taken away, which arrives
//! on whichever task took it. The service may hold its lock when it calls in here; nothing here
//! calls the service, the microphone or Bluetooth with the test's own lock held.

//! Where a clip goes in the external RAM: after the memory trial's ring, before the spool (spool.h).
//! The trial's hand-run check uses the same memory (memory_trial.c), so only one of the two runs at
//! a time. 48 s of both microphones fit.
#ifndef DUAL_MIC_TEST_EXTRAM_OFFSET
#define DUAL_MIC_TEST_EXTRAM_OFFSET (1U * 1024U * 1024U)
#endif
#define DUAL_MIC_TEST_MAX_SECONDS (48U)

//! Answers one DUAL_MIC_TEST request.
//! @param can_record whether the service allows the microphone to be used now
//! @return an AudioCompanionAckStatus
uint8_t dual_mic_test_handle_request(const AudioCompanionDualMicTestMsg *msg, bool can_record);

//! Whether a clip is being recorded or kept, or is about to be.
bool dual_mic_test_holds_clip(void);

//! The link to the receiver ended: stop sending. A clip is kept for its return.
void dual_mic_test_link_lost(void);

//! The receiver was forgotten or recording was switched off: end any recording and erase the clip.
void dual_mic_test_erase(void);

//! Implemented by the service: a transfer wants the link quick, or no longer does.
void audio_companion_set_dual_mic_transfer(bool active);
