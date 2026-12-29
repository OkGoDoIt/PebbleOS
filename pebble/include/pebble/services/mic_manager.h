/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <pebble/core/pebble_tasks.h>

//! Arbitrates the single microphone between kernel clients.
//!
//! Dictation (the system voice UI) has priority over app capture: acquiring for dictation while an
//! app owns the mic preempts the app, which is told through its preempted callback before the mic
//! is restarted. An app cannot acquire the mic while dictation owns it. The OS mic banner is shown
//! while an app client owns the running mic.
//!
//! A background client records only while nobody else wants the mic: dictation and apps take it
//! away like dictation takes it from an app, a dictation session stops it as soon as it begins,
//! and it is told once the mic is free again. While it holds the mic for a user action, apps are
//! refused as they are by any other owner. It never shows the banner.

//! Sample rate of the frames clients receive, in Hz.
#define MIC_MANAGER_SAMPLE_RATE 16000

//! Channels of the frames clients receive.
#define MIC_MANAGER_CHANNELS 1

//! Channels of the frames of a client that asks for both microphones, interleaved; the first is
//! the microphone every other client hears.
#define MIC_MANAGER_DUAL_MIC_CHANNELS 2

//! Handler for a full frame of captured audio, called on SysWorkq.
//! @param samples Captured samples, the buffer passed when acquiring.
//! @param sample_count Number of 16-bit samples in @p samples.
//! @param context User context passed when acquiring.
typedef void (*MicDataHandlerCB)(int16_t *samples, size_t sample_count, void *context);

typedef enum MicClient {
  MicClientNone = 0,
  MicClientVoiceDictation,
  MicClientAppStream,
  MicClientAppCapture,
  MicClientBackground,
  //! The audio companion's two-microphone test: an app to the others, recording both microphones
  MicClientDualMicTest,
} MicClient;

typedef enum MicManagerAppCheck {
  MicManagerAppOk = 0,
  MicManagerAppNotForeground,
  MicManagerAppWatchface,
} MicManagerAppCheck;

//! Whether `task` is a foreground app in focus, the only kind that may use the mic.
MicManagerAppCheck mic_manager_check_app(PebbleTask task);

//! Called (without the manager lock held) when the client's mic is taken away. The client must
//! not call mic_manager_release() for the lost session; it is already released.
typedef void (*MicManagerPreemptedCb)(void *context);

//! Called (without the manager lock held, on the task that freed the mic) once the mic is free
//! after the background client was refused or preempted. It must not block or call the manager.
typedef void (*MicManagerFreeCb)(void *context);

void mic_manager_init(void);

//! Starts the microphone for a client, which receives frames of @p buffer_len samples in
//! @p buffer. The buffer is owned by the manager until the client releases the mic or is
//! preempted.
//! @return true if the client now owns the running microphone
bool mic_manager_acquire(MicClient client, MicDataHandlerCB handler, void *context, int16_t *buffer,
                         size_t buffer_len, MicManagerPreemptedCb on_preempted,
                         void *preempt_context);

//! As mic_manager_acquire(), recording @p channels microphones: MIC_MANAGER_CHANNELS or
//! MIC_MANAGER_DUAL_MIC_CHANNELS. @p buffer_len counts the samples of every channel.
bool mic_manager_acquire_channels(MicClient client, uint8_t channels, MicDataHandlerCB handler,
                                  void *context, int16_t *buffer, size_t buffer_len,
                                  MicManagerPreemptedCb on_preempted, void *preempt_context);

//! Holds the idle mic for an app client whose start is pending, so other apps see it as busy.
//! Only that client or dictation may then acquire it. Cleared by acquire or release.
//! @return true if the mic was idle and unreserved
bool mic_manager_reserve(MicClient client);

//! Stops the microphone if the client owns it and drops its reservation. No-op otherwise.
void mic_manager_release(MicClient client);

//! Set for a whole dictation session, from before it takes the audio endpoint until it ends. Apps
//! can neither reserve nor acquire the mic meanwhile.
void mic_manager_set_dictation_active(bool active);

MicClient mic_manager_get_owner(void);

//! @return true while the mic is owned or reserved, or a dictation session runs. A background
//! owner counts only while it holds the mic.
bool mic_manager_is_busy(void);

//! Sets who to tell when the mic is free again for the background client.
void mic_manager_set_background_free_cb(MicManagerFreeCb cb, void *context);

//! While set, apps can neither take the mic from the background client nor reserve it, and it
//! counts as busy; dictation still takes it. Has effect only while the background client owns
//! the mic; the client clears it when the user action ends.
void mic_manager_set_background_held(bool held);

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
struct mic_source_work {
  uint64_t period_cycles;
  uint64_t copy_cycles;
  uint32_t periods;
};

//! Take and clear the queue work since the last sample. Independent of the boot loss counters.
void mic_source_take_work(struct mic_source_work *work);
#endif

//! Audio lost before it reached any client, since boot. Neither is reported any other way.
struct mic_source_drop_stats {
  //! Milliseconds of samples dropped because the queue to SysWorkq was full.
  uint32_t dropped_ms;
  //! Milliseconds the second microphone lost to its own queue. The first lost none of them.
  uint32_t second_dropped_ms;
  //! Periods the device reported missed.
  uint32_t xruns;
};

void mic_source_get_drop_stats(struct mic_source_drop_stats *stats);

//! Whether the queue to the client is more than half full: the watch is busy with something else,
//! and audio is lost next. For a client's data handler, to leave out work it can do without.
bool mic_source_is_behind(void);

//! Samples of each microphone lost between the frame before and the one the client's data handler
//! was just given, because the queue was full. For that handler to call.
uint32_t mic_source_lost_before_frame(void);

//! Whether the frame the client's data handler was just given has silence for the second
//! microphone, because its own queue had no room for it. For that handler to call.
bool mic_source_second_missing(void);
