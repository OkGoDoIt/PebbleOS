/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include <pbl/util/uuid.h>

#include <pebble/graphics/ui/click.h>
#include <pebble/services/audio_companion_private.h>
#include <pebble/services/runlevel.h>

//! Audio companion background streaming service. Captures microphone audio,
//! encodes it with Speex, and streams it over a dedicated watch-hosted GATT
//! service to a single authorized third-party receiver app. Fail-closed by
//! design: nothing is captured unless the user enabled the feature, and
//! nothing is sent before the receiver authorizes on the current connection.

typedef struct {
  AudioCompanionServiceState state;
  uint32_t captured_frames;
  uint32_t sent_frames;
  uint32_t send_backpressure_events;
  uint32_t gap_records;
  uint32_t dropped_overflow_frames;
  uint32_t mic_conflicts;
  //! 20 ms frames the silence detector skipped, and how many separate runs produced them.
  uint32_t suppressed_silence_frames;
  uint32_t silence_runs;
  //! Live detector readout, so a person holding the watch in a quiet room can see WHY it is or is
  //! not suppressing. Without these the counter above is unfalsifiable: it read zero for three
  //! months and nothing on the watch could say whether the room was too loud or the rule was
  //! unsatisfiable. `silence_level` is the high-passed mean absolute PCM of the last 20 ms frame,
  //! measured before Speex's x3 gain; `silence_enter_threshold` is what the active mode compares
  //! it against (0 when Skip Silence is Off); `silence_quiet_permille` is how much of the arming
  //! window is currently under that threshold, out of 1000.
  uint32_t silence_level;
  //! Mean-abs of the same frame WITHOUT the high-pass. Shown beside `silence_level` because the
  //! gap between them is the one measurement no recording can supply: everything the high-pass
  //! removes lives below 40 Hz, which Speex discards, so a wrist that is drowning the detector in
  //! sub-audio rumble looks identical to a quiet one in every stored segment.
  uint32_t silence_raw_level;
  uint32_t silence_enter_threshold;
  //! Level at or above which suppression ends. Deliberately below the quiet threshold.
  uint32_t silence_resume_threshold;
  uint16_t silence_quiet_permille;
  bool silence_suppressing;
  uint32_t spool_bytes;
  uint32_t spool_high_water_bytes;
  uint32_t loss_alerts_posted;
  //! Free kernel heap. Capture churns 4 KB spool chunks and a ~10 KB mic buffer continuously, so
  //! a downward drift here over a long session is the signal for a leak or heap fragmentation.
  uint32_t kernel_heap_free_bytes;
  //! Seconds the microphone driver has actually been running since boot, against seconds of
  //! uptime. The microphone is the feature's dominant power cost (PDM rails, DMA, and a core
  //! that cannot sleep deeply while it runs), so this pair is the duty cycle every power policy
  //! -- silence suppression, the stationary mute, the quiet-room mute -- exists to lower, and
  //! the one number that turns a battery-percent-per-hour reading into a judgement of a build.
  uint32_t mic_on_seconds;
  uint32_t uptime_seconds;
  //! The power run level the service is currently seeing. Worth surfacing because it decides more
  //! than capture: services_normal's table also gates DATA LOGGING uploads on RunLevel_Normal, so
  //! a watch parked in Stationary stops handing the official app its analytics heartbeat -- which
  //! is what an unexplained "0%" on that app's Battery screen looks like from the cloud side.
  RunLevel runlevel;
  //! Where the spool keeps its audio and how much it may hold; records that failed their check.
  uint32_t spool_capacity_bytes;
  uint32_t spool_check_failures;
  bool spool_external;
} AudioCompanionDiagnostics;

void audio_companion_init(void);

//! Re-reads the persisted settings once the shell prefs file has loaded. audio_companion_init()
//! runs before that load, so this restores the user's settings after a (re)boot.
void audio_companion_handle_prefs_loaded(void);

bool audio_companion_is_enabled(void);
//! Persists the pref and applies it to the running service.
void audio_companion_set_enabled(bool enabled);
//! Applies an already-persisted pref value (called from prefs restore).
void audio_companion_apply_enabled(bool enabled);
//! Runtime power policy gate from the runlevel system. This does not change
//! the user's persisted Background Audio preference.
void audio_companion_set_runlevel(RunLevel runlevel);

//! Whether Bluetooth must stay up in @p runlevel for the companion's sake: true in Stationary
//! while capture is enabled and a receiver is bound. The upstream runlevel table turns the radio
//! off in Stationary, which would end the stream; the service mutes the microphone itself while
//! the watch is still and quiet (see prv_update_stationary_mute_locked).
bool audio_companion_keeps_bluetooth_enabled(RunLevel runlevel);

typedef enum {
  AudioCompanionSilenceModeOff = 0,
  AudioCompanionSilenceModeLight = 1,
  AudioCompanionSilenceModeBalanced = 2,
  AudioCompanionSilenceModeAggressive = 3,
  AudioCompanionSilenceModeCount,
} AudioCompanionSilenceMode;

bool audio_companion_get_pause_stationary_enabled(void);
void audio_companion_set_pause_stationary_enabled(bool enabled);
bool audio_companion_get_pause_low_power_enabled(void);
void audio_companion_set_pause_low_power_enabled(bool enabled);
bool audio_companion_get_silence_suppression_enabled(void);
void audio_companion_set_silence_suppression_enabled(bool enabled);
AudioCompanionSilenceMode audio_companion_get_silence_mode(void);
void audio_companion_set_silence_mode(AudioCompanionSilenceMode mode);

AudioCompanionServiceState audio_companion_get_state(void);
void audio_companion_get_diagnostics(AudioCompanionDiagnostics *diag_out);

//! Copies the persisted reboot flight-recorder ring (see reboot_trace.h) so the
//! watch Settings UI can show why the watch last restarted. Defined in the
//! audio_companion service; struct lives in services/audio_companion/reboot_trace.h.
struct AudioCompanionRebootTrace;
void audio_companion_get_reboot_trace(struct AudioCompanionRebootTrace *out);

bool audio_companion_get_receiver_name(char *buf, size_t buf_size);

//! Asks the connected receiver app whether the phone is actually playing audio
//! (PHONE_MEDIA_QUERY). Its answer arrives later through music_set_phone_audio_report().
//! @return False when no authorized receiver is listening, so no answer will come.
bool audio_companion_query_phone_media(void);

//! What marking a moment did.
typedef enum {
  //! Marked while recording: the moment is in the audio.
  AudioCompanionMarkRecorded = 0,
  //! Marked, but nothing is recording: the receiver keeps the time alone.
  AudioCompanionMarkNotRecording,
  //! No receiver has been set up, so there is nowhere for a mark to go.
  AudioCompanionMarkNoReceiver,
  AudioCompanionMarkQueueFull,
  AudioCompanionMarkSaveFailed,
} AudioCompanionMarkResult;

//! The wearer marked this moment as important (MOMENT_MARK). Goes to the receiver now, or is
//! kept durably until the phone confirms it saved it. Refuses when the queue is full. Any task.
AudioCompanionMarkResult audio_companion_mark_moment(void);
//! User revoke from watch Settings: wipes identity, notifies the app, stops.
void audio_companion_forget_receiver(void);

//! Pause recording because someone else has the mic, and resume once it is free. mic_manager
//! drives these; dictation and foreground apps always win.
void audio_companion_mic_conflict_begin(void);
void audio_companion_mic_conflict_end(void);

//! Consent UI integration: the UI layer registers a handler that shows the
//! on-watch prompt; with no handler registered, consent requests are denied
//! (fail closed). The handler must eventually call
//! audio_companion_handle_consent_response (a 60 s timeout declines).
//! Invoked on the system task with the service lock held: implementations
//! must defer UI work to KernelMain and must not call
//! audio_companion_handle_consent_response() synchronously.
typedef void (*AudioCompanionConsentHandler)(const char *receiver_name);
typedef void (*AudioCompanionEnableHandler)(void);
void audio_companion_set_consent_handler(AudioCompanionConsentHandler handler);
void audio_companion_handle_consent_response(bool granted);
void audio_companion_set_enable_handler(AudioCompanionEnableHandler handler);
void audio_companion_handle_enable_response(bool granted);

// ---- Push-to-talk (PROTOCOL.md 4.4) ----
//
// The wearer holds a button, asks the receiver's assistant, and reads the answer here. The mic is
// on for a question only while the button is held: armed at the press so the first words are
// kept, and dropped on the watch if the hold is never confirmed. The service owns the mic either
// way; push-to-talk works whatever recording is doing, and never adds to the recording what
// recording would not have captured.

//! What the watch shows for the current (or last) question.
typedef enum {
  AudioCompanionAssistantPhaseIdle = 0,
  //! The mic is live for a question.
  AudioCompanionAssistantPhaseListening,
  //! Released; the last of the audio is going out.
  AudioCompanionAssistantPhaseSending,
  //! Sent; the assistant is working on it.
  AudioCompanionAssistantPhaseWaiting,
  //! The answer is arriving.
  AudioCompanionAssistantPhaseAnswering,
  AudioCompanionAssistantPhaseDone,
  AudioCompanionAssistantPhaseError,
} AudioCompanionAssistantPhase;

//! Errors the watch decides itself, beside the receiver's AudioCompanionAssistantError codes.
#define AUDIO_COMPANION_ASSISTANT_ERROR_PHONE_UNAVAILABLE (0x81)
#define AUDIO_COMPANION_ASSISTANT_ERROR_MIC_UNAVAILABLE   (0x82)

#define AUDIO_COMPANION_ASSISTANT_HEARD_BYTES  (AUDIO_COMPANION_ASSISTANT_TEXT_MAX_BYTES + 1)
#define AUDIO_COMPANION_ASSISTANT_STATUS_BYTES (64)
#define AUDIO_COMPANION_ASSISTANT_ANSWER_BYTES (1536)
#define AUDIO_COMPANION_ASSISTANT_OPTION_BYTES (AUDIO_COMPANION_ASSISTANT_OPTION_MAX_BYTES + 1)

typedef struct {
  //! Bumped on every change, so a screen can redraw only when something moved.
  uint32_t generation;
  uint8_t turn;
  AudioCompanionAssistantPhase phase;
  //! Phase Error: an AudioCompanionAssistantError or AUDIO_COMPANION_ASSISTANT_ERROR_*.
  uint8_t error;
  //! Listening: how long the question has run, and the limit.
  uint16_t recorded_ds;
  uint16_t max_seconds;
  bool reached_max;
  char heard[AUDIO_COMPANION_ASSISTANT_HEARD_BYTES];
  char status[AUDIO_COMPANION_ASSISTANT_STATUS_BYTES];
  char answer[AUDIO_COMPANION_ASSISTANT_ANSWER_BYTES];
  //! The answer was longer than the watch keeps; it ends in an ellipsis.
  bool answer_truncated;
  //! The receiver began this exchange (ASSISTANT_UPDATE Begin): a message the assistant sent by
  //! itself has no question; a late answer has its question in `heard`.
  bool from_receiver;
  //! When the exchange began (UTC), so an older one can show its time.
  time_t began_at;
  //! What the wearer can pick to reply, in order.
  uint8_t option_count;
  char options[AUDIO_COMPANION_ASSISTANT_MAX_OPTIONS][AUDIO_COMPANION_ASSISTANT_OPTION_BYTES];
  //! A question asked after this exchange came to nothing it could send (the receiver heard no
  //! words: AudioCompanionAssistantErrorDidNotCatch), so this exchange is shown again. 0 for none.
  uint8_t notice;
} AudioCompanionAssistantView;

//! Whether a receiver that can take a question is attached right now.
bool audio_companion_ptt_available(void);

//! The button is down and its hold belongs to the assistant: start the mic and keep what it hears
//! on the watch. False when no receiver can take a question or the mic is unavailable. Any task.
bool audio_companion_ptt_arm(ButtonId button, AudioCompanionPttTrigger trigger);

//! The hold is confirmed: the question begins, with everything heard since the press. Any task.
void audio_companion_ptt_commit(void);

//! Abandon the current question: before the commit nothing is sent; after it the receiver is told
//! the question was cancelled. Any task.
void audio_companion_ptt_cancel(void);

//! Every button press and release, from the kernel's button dispatch (KernelMain), whatever is on
//! screen: the release that ends a question is never lost to an animation.
void audio_companion_ptt_handle_button(ButtonId button, bool pressed);

//! Copies what the watch should show. Returns the view's generation. Any task.
uint32_t audio_companion_assistant_get_view(AudioCompanionAssistantView *out);

//! Until the question under way is answered or fails, copies the exchange the watch showed before
//! it began, and returns true. That exchange comes back if the question comes to nothing: a hold
//! released too soon to be a question, or one the receiver heard no words in, leaves the
//! conversation as it was. False when there is none. Any task.
bool audio_companion_assistant_get_before(AudioCompanionAssistantView *out);

//! A notification posted while the assistant's screen was closed, and the turn it was about.
typedef struct {
  Uuid id;
  uint8_t turn;
} AudioCompanionAssistantMissed;

//! The assistant's screen is showing the conversation: what arrives now is read there, not sent
//! as a notification. Copies into `missed` (oldest first) the notifications posted while it was
//! closed, for the screen to show those exchanges too, and returns how many; they stay until
//! audio_companion_assistant_take_back().
uint8_t audio_companion_assistant_screen_opened(AudioCompanionAssistantMissed *missed, uint8_t max);

//! Removes notifications the screen has now shown, like a message read on the phone. Any task.
void audio_companion_assistant_take_back(const AudioCompanionAssistantMissed *missed,
                                         uint8_t count);

//! The assistant's screen closed. A question whose button is still held is abandoned; one
//! already sent keeps going, and its answer arrives as a notification. A failure that was on
//! screen is cleared; an answer stays, to be shown the next time.
void audio_companion_assistant_screen_closed(void);

//! The wearer picked option `index` of turn `turn`'s answer: the receiver sends it to the
//! assistant as the wearer's reply, and its answer follows on the same turn. False when that
//! answer is no longer the one shown, or no receiver can take it. Any task.
bool audio_companion_assistant_pick(uint8_t turn, uint8_t index);

//! Launch codes of the actions on the assistant's notifications (the assistant screen reads them
//! from APP_LAUNCH_TIMELINE_ACTION): open the conversation, or pick an option of a turn's answer.
#define AUDIO_COMPANION_ASSISTANT_LAUNCH_OPEN (1u)
#define AUDIO_COMPANION_ASSISTANT_LAUNCH_PICK (1u << 16)
#define AUDIO_COMPANION_ASSISTANT_LAUNCH_PICK_CODE(turn, index) \
  (AUDIO_COMPANION_ASSISTANT_LAUNCH_PICK | ((uint32_t)(turn) << 8) | (uint32_t)(index))
//! Opens the conversation at turn `turn`'s exchange.
#define AUDIO_COMPANION_ASSISTANT_LAUNCH_OPEN_AT (1u << 17)
#define AUDIO_COMPANION_ASSISTANT_LAUNCH_OPEN_CODE(turn) \
  (AUDIO_COMPANION_ASSISTANT_LAUNCH_OPEN_AT | ((uint32_t)(turn) << 8))

//! Who turns an exchange into a watch notification, so the service holds no UI. `build` runs
//! under the service's lock (allocation only: no flash, no waiting) and returns NULL when it
//! can't; `post` adds what `build` made, frees it, and gives the notification's id; `remove`
//! takes one back. `post` and `remove` run on the system task.
typedef struct {
  void *(*build)(const AudioCompanionAssistantView *view);
  void (*post)(void *built, Uuid *id_out);
  void (*remove)(const Uuid *id);
} AudioCompanionAssistantNotifier;

void audio_companion_assistant_set_notifier(const AudioCompanionAssistantNotifier *notifier);

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_UI_SHELL
//! Development only: what the assistant's screen shows, as if a receiver were attached. NULL goes
//! back to the real state.
void audio_companion_assistant_shell_view(const AudioCompanionAssistantView *view);
#endif

//! How often a backlog catch-up checks that it still needs the fast link.
#define PBL_BT_MIN_LATENCY_MODE_TIMEOUT_AUDIO_SECS 10U
