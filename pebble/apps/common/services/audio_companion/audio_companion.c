/* SPDX-License-Identifier: Apache-2.0 */

#include "power.h"

#include <pebble/services/audio_companion.h>
#include <pebble/services/notifications/do_not_disturb.h>

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MUSE
#include <pebble/services/audio_companion/muse_setup_relay.h>
#endif

#include <pebble/services/audio_companion/auth.h>
#include <pebble/services/audio_companion/dual_mic_test.h>
#include <pebble/services/audio_companion/memory_trial.h>
#include <pebble/services/audio_companion/presence.h>
#include <pebble/services/audio_companion/reboot_trace.h>
#include <pebble/services/audio_companion/spool.h>
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
#include <pebble/services/audio_companion/assistant_view.h>
#include <pebble/services/audio_companion/watch_actions.h>
#endif

#include <pbl/bluetooth/audio_companion.h>
#include <pbl/kernel/assert.h>
#include <pbl/kernel/malloc.h>
#include <pbl/kernel/mutex.h>
#include <pbl/kernel/work.h>
#include <pbl/logging/logging.h>
#include <pbl/wire/wire.h>

#include <pebble/core/pebble_tasks.h>
#include <pebble/services/battery/battery_state.h>
#include <pebble/services/mic_manager.h>
#include <pebble/services/music.h>
#include <pebble/services/runlevel.h>
#include <pebble/services/voice/voice_speex.h>
#include <pebble/shell/prefs.h>
#include <pebble/system/reboot_reason.h>
#include <pebble/system/version.h>
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL
#include <pbl/drivers/ram.h>
#if !defined(CONFIG_SCRATCH_HEAP_SHARED) && !defined(UNITTEST)
#error "The spool lays out its part of the external RAM and cannot share it with the scratch heap"
#endif
#endif
#include <pbl/kernel/time.h>
#include <pbl/task_wdt/task_wdt.h>
#include <pbl/util/rand32.h>

#include <pebble/services/time.h>

#ifndef UNITTEST
#include <pebble/services/notifications/notifications.h>
#include <pebble/services/timeline/attribute.h>
#include <pebble/services/timeline/item.h>
#endif

#include <inttypes.h>
#include <string.h>

PBL_LOG_MODULE_DEFINE(service_audio_companion, CONFIG_SERVICE_AUDIO_COMPANION_LOG_LEVEL);

#ifndef CONFIG_AUDIO_COMPANION_LOW_BATTERY_PERCENT
#define CONFIG_AUDIO_COMPANION_LOW_BATTERY_PERCENT 20
#endif

//! How often the transport is serviced while streaming, and how much audio has to be waiting
//! before the capture path asks for a slice ahead of the timer.
//!
//! These used to be 150 ms and 8 frames -- one notification's worth -- so the watch woke the
//! NewTimers and KernelBG tasks, the HCI IPC and the LCPU, and the phone's Core Bluetooth
//! delegate, about seven times a second, each time for a single 253-byte notification. The
//! notification COUNT is set by the MTU and cannot change here; what can is how they are grouped.
//! 400 ms / 20 frames sends the same audio as two or three back-to-back notifications in one
//! slice: a third of the wake-ups at both ends, and a connection event that carries several LL
//! packets instead of one. The audio arrives 0.4 s later than it did, against a spool that holds
//! a minute and a half.
#define DRAIN_PERIOD_MS             (400)
#define DRAIN_PUSH_THRESHOLD_FRAMES (20)
//! How often a backlog is serviced. Frames arriving ask for slices of their own, but in quiet, and
//! once capture is paused, none do, and at the period above what both microphones recorded (two
//! frames to a notification) would go out hardly faster than it was recorded.
#define DRAIN_BACKLOG_PERIOD_MS (100)
//! Cap the BLE notifications sent in a single drain callback, and let the repeating drain timer
//! pace the next slice rather than re-posting immediately.
//!
//! This is transport backpressure, not just callback length. Notifications reach the BT
//! controller through a 512-byte SiFli IPC ring. ipc_queue_write() busy-waits with no
//! schedule point while that ring is full; the HCI transport now sleeps instead of spinning
//! (hci_sf32lb52.c:prv_ipc_write), so a full ring can no longer starve KernelBG. The burst
//! cap still matters: sleeping 1 ms per blocked write keeps NimbleHost off the CPU, but a
//! huge offered load still fills the ring and delays every other HCI packet. KernelBG's task
//! watchdog channel expires when one system-task callback runs longer than
//! CONFIG_TASK_WDT_TIMEOUT_MS (waiting for work never counts), so a callback held up that long
//! is still a watchdog reset recorded against KernelBG.
//!
//! Draining a backlog as fast as NimBLE accepts mbufs keeps that ring permanently full.
//! The HCI path now sleeps rather than spinning, so that no longer watchdog-resets the
//! watch, but it still stalls every other HCI packet for the duration. Bound each burst to
//! what the link can absorb inside one drain period: 6 x (MTU-3) per 400 ms is roughly
//! 3.8 KB/s against the ~2.5 KB/s the 16.8 kbps Speex stream produces (~1.6 KB/s at 9.8 kbps), so
//! a backlog still catches up while leaving the transport idle between slices.
//! (It was 4 per 150 ms; the slice grew with the period so the base rate is about the same.)
#define DRAIN_MAX_BATCHES_PER_CALL (6)
//! Catch-up ceiling. A backlog that only ever drains at a few times real time never recovers on a
//! busy day, but the hazard above is *sustained* ring saturation, not burst size as such -- and
//! pbl_bt_audio_companion_notify_data() returning false means NimBLE would not take another
//! mbuf, which is a different layer than the 512-byte IPC ring. Pace the burst
//! additive-increase / multiplicative-decrease: widen it by DRAIN_BURST_STEP only after a whole
//! slice was accepted while a real backlog remained, and collapse straight back to the base burst
//! on the first refusal. The link never gets more than one over-sized slice before we retreat.
//!
//! 12 x (MTU-3) per 400 ms is ~7.6 KB/s, ~3x the ~2.5 KB/s the 16.8 kbps Speex stream
//! produces, and it is reached only after three consecutive clean slices (1.2 s). On the heap the
//! spool holds at most CONFIG_AUDIO_COMPANION_SPOOL_MAX_BYTES (~98 s of audio), whose backlog
//! clears in under half a minute of bursting; a full external spool (an hour) takes ten to fifteen
//! minutes. Then the burst falls back to the base and the radio goes idle between slices again.
//! Twelve is also where NimBLE's 12-block msys pool runs out, so a wider slice would only be
//! refused. Steady-state streaming never leaves the base burst, so ordinary airtime and battery
//! are unchanged.
#define DRAIN_MAX_BATCHES_CATCH_UP (12)
#define DRAIN_BURST_STEP           (2)
//! Only widen once the backlog is deeper than a base slice can clear, so a single late frame
//! cannot buy extra airtime.
#define DRAIN_BURST_BACKLOG_FRAMES \
  (AUDIO_COMPANION_MAX_FRAMES_PER_DATA_MSG * DRAIN_MAX_BATCHES_PER_CALL)
//! Ask for the fast link once this much waits to be sent, ten seconds of audio, whatever let it
//! pile up. The phone may take a single notification per connection event for many minutes on end.
//! On the relaxed link that is one per 60 ms, 33 frames a second with both microphones, two frames
//! to a notification, against the 50 recorded: what waits then only grows.
#define CATCH_UP_BACKLOG_FRAMES (10 * 1000 / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS)
//! Stop capturing if a streaming session goes this long with no control message from the
//! receiver. The phone checkpoints every ~0.5-2 s while receiving, so a long silence means the
//! app is gone even when the watch never saw a BLE disconnect (e.g. the receiver shares the link
//! with the official app and only dropped its own GATT connection).
#define RECEIVER_LIVENESS_TIMEOUT_MS (15 * 1000)
//! How long capture keeps running for a receiver that is not there before the microphone parks.
//!
//! The spool is drop-oldest, so while offline the watch keeps a rolling window of the most recent
//! audio and reports what it shed as SpoolOverflow gaps. The only reason to stop is battery, and
//! that is a question of minutes, not of the first dropped frame. Ten minutes comfortably outlasts
//! every transient the phone produces — an iOS suspension, a memory jettison and relaunch, a walk
//! out of Bluetooth range and back — while still not running the microphone all night for a phone
//! that has been switched off.
#define OFFLINE_CAPTURE_PARK_MS (10 * 60 * 1000)
//! In the external RAM it is the room that decides, not the time: what is there is kept, and the
//! microphone parks once only this much is free, about an hour and a half of talk away. The second
//! microphone's audio has made way for the first's by then (audio_companion_spool_drop_second). The
//! rest stays free so that recording can start again with the phone back, before it has taken any.
#define SPOOL_RESERVE_PERCENT   (5)
#define SPOOL_RESERVE_MIN_BYTES (2U * AUDIO_COMPANION_SPOOL_EXTERNAL_CHUNK_BYTES)
//! How often, in frames, one chunk may give up its second microphone's audio at the reserve: a few
//! milliseconds of work each, and many times faster than recording both fills them.
#define SPOOL_MAKE_ROOM_FRAMES (8)
//! How long the microphone stays off between listen windows while muted for stationary.
//!
//! The cost of being wrong in this direction is bounded and small — a couple of minutes at the
//! head of a conversation that began while the wrist happened to be still — and the saving is the
//! PDM hardware being off for the other ~97% of the time. Anything much shorter stops being a
//! power saving at all; anything much longer starts losing the beginning of meetings.
#define POWER_SAVE_LISTEN_INTERVAL_MS (2 * 60 * 1000)
//! How long the microphone stays on during a listen window, and how much of that the mute verdict
//! needs to hear.
//!
//! BUG: the window was 5,000 ms and the verdict was `s_silence_suppressing`, which at the default
//! mode needed 5,000 ms of quiet to become true -- so the verdict could never be reached inside
//! the window that existed to collect it, and the stationary mute could not re-engage after its
//! first listen. That mute is the ONLY path that stops mic_start(): suppression saves the encoder
//! and the radio, but the PDM rails, clocks and buffers come down only here. The arithmetic
//! switched off the largest saving the service has.
//!
//! The fix is on the verdict, not the window. Arming windows are now 5-20 s long (see the mode
//! table), and stretching every listen to fit the longest would leave the microphone on for a
//! sixth of each cycle -- most of what the mute was saving. So the listen window stays short and
//! the mute asks the narrower question it actually needs answered: of what this window heard, was
//! the mode's quiet fraction of it quiet? Same threshold, same bar, less evidence, and being
//! wrong costs at most one listen interval of a conversation that the next window picks up.
#define POWER_SAVE_LISTEN_WINDOW_MS (6 * 1000)
//! Frames the verdict must actually have heard, leaving ~1 s of the window for the mic to start.
#define POWER_SAVE_LISTEN_MIN_FRAMES (5000 / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS)
//! How often we re-ask the question while stationary but NOT muted (i.e. the room has voices in
//! it). Only a timer and a bool — the microphone is already on — so this is about noticing when a
//! meeting ends, not about power.
#define POWER_SAVE_RECHECK_MS (30 * 1000)
//! How the stationary mute's quiet bar relaxes the longer the wrist has been still.
//!
//! The verdict reuses the suppression detector's bar (98% of a window under the quiet threshold),
//! which was chosen so that suppression never clips speech. Measured against 116.5 h of this
//! watch's own recordings, non-speech audio sits above that threshold in roughly 3-5% of frames --
//! a chair, a breath, a sleeve -- so a 6 s listen window meets the 98% bar only 12% of the time,
//! and no more often in the small hours than at noon. Left at that bar the mute engages rarely and
//! is undone by the first listen window that hears a rustle, and the microphone runs for most of a
//! night the wrist never moved.
//!
//! Stillness is the other half of the evidence, and it keeps accumulating after the runlevel
//! service's thirty minutes. An hour without wrist motion is still possibly a lecture; two hours
//! is a nightstand or a film, and the cost of being wrong there is one two-minute listen interval
//! of a conversation the next window then picks up. So the bar steps down with time in the
//! Stationary runlevel: 98% for the first half hour there (an hour still in total), 95% for the
//! next hour, 90% after that. The suppression detector itself is untouched; this only decides
//! whether a still wrist may switch the microphone off.
#define STATIONARY_VERDICT_RELAX_1_MS       (30 * 60 * 1000)
#define STATIONARY_VERDICT_RELAX_1_PERMILLE (950)
#define STATIONARY_VERDICT_RELAX_2_MS       (90 * 60 * 1000)
#define STATIONARY_VERDICT_RELAX_2_PERMILLE (900)
//! The speech latch: how a still wrist decides once it has heard people talking.
//!
//! The plain verdict asks every 30 s whether the last few seconds were quiet, and the pause
//! between two turns of a conversation answers yes: the mic went off for two minutes, a listen
//! window heard the conversation still going, and 35 s later the next pause cut it again. So a
//! stretch that began with a listen window hearing voices latches once a recheck finds LATCH of
//! the detector's window loud, and a latched stretch mutes only after RELEASE_BINS whole rechecks,
//! all heard, are RELEASE_QUIET quiet. A loud listen window right after a latched stretch latches
//! again at once. Aggressive keeps the plain verdict: it is the mode that trades speech for
//! battery.
#define SILENCE_MODE_LIGHT_LATCH_LOUD_PERMILLE         (400)
#define SILENCE_MODE_LIGHT_RELEASE_BINS                (4)
#define SILENCE_MODE_LIGHT_RELEASE_QUIET_PERMILLE      (930)
#define SILENCE_MODE_BALANCED_LATCH_LOUD_PERMILLE      (400)
#define SILENCE_MODE_BALANCED_RELEASE_BINS             (3)
#define SILENCE_MODE_BALANCED_RELEASE_QUIET_PERMILLE   (900)
#define SILENCE_MODE_AGGRESSIVE_LATCH_LOUD_PERMILLE    (0)
#define SILENCE_MODE_AGGRESSIVE_RELEASE_BINS           (0)
#define SILENCE_MODE_AGGRESSIVE_RELEASE_QUIET_PERMILLE (0)
//! Rechecks the release can look back over, which sizes its ring.
#define STATIONARY_RELEASE_MAX_BINS (4)
//! Frames a release may be short of its whole rechecks, for timer slack and mic startup.
#define STATIONARY_RELEASE_SLACK_FRAMES (100)
//! Mic-conflict retry backoff. Starts quickly, because the common cause -- dictation holding the
//! microphone -- clears in seconds; settles slowly, because the other cause is heap pressure and
//! retrying hard under that makes it worse.
#define CAPTURE_RETRY_MIN_MS (1000)
#define CAPTURE_RETRY_MAX_MS (30 * 1000)

//! How long an Info read waits for s_lock. It runs on the NimBLE host thread, which the task
//! watchdog resets after CONFIG_TASK_WDT_TIMEOUT_MS (5 s); a read that times out fails and the
//! phone reads again.
#define INFO_READ_LOCK_TIMEOUT_MS (2000)

//! How long a continuously suppressed silence runs before the watch probes its receiver.
//!
//! While suppressing, the watch deliberately sends nothing at all -- which is exactly why
//! prv_check_receiver_liveness_locked() skips its check: on iOS a perfectly healthy receiver is
//! suspended during the quiet, precisely BECAUSE no notifications are arriving to wake it, and
//! stopping capture on it would be a bug far worse than the one the check prevents.
//!
//! But "skipped" had become "off". prv_drain_locked() -- the only caller of that check -- stops
//! its own timer once suppressing with nothing pending, so a receiver that really was gone (the
//! app force-quit, the phone rebooted) left the microphone running and the state reading
//! "Streaming" indefinitely, which is the one outcome the check exists to prevent.
//!
//! So probe rather than assume. One control notification wakes a suspended iOS app, whose
//! keepalive then re-arms liveness through the ordinary path; capture stops only if the probe
//! itself goes unanswered.
#define SILENCE_PROBE_INTERVAL_MS         (60 * 1000)
#define CONSENT_TIMEOUT_MS                (AUDIO_COMPANION_CONSENT_TIMEOUT_SECONDS * 1000)
#define LOW_BATTERY_RESUME_HYSTERESIS_PCT (5)
//! Alert when this many frames have been lost since the last alert (30 s of audio).
#define LOSS_ALERT_THRESHOLD_FRAMES     (30 * 1000 / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS)
#define LOSS_ALERT_MIN_INTERVAL_SECONDS (6 * 60 * 60)
//! Least time between two WATCH_STATS that nobody asked for. They are only ever sent alongside
//! traffic that has the receiver awake anyway (audio going out, or a state change), so this
//! bounds the log's size, not the phone's wake-ups.
#define WATCH_STATS_MIN_INTERVAL_S (5 * 60)
//! How often STREAM_TIME rides with audio, after the one that follows every STREAM_START.
#define STREAM_TIME_INTERVAL_S (30)
//! How long a pause goes on trying to send what is held with nothing getting through. What is left
//! then waits in the spool for capture to resume, rather than waking the watch for a receiver that
//! refuses it. While audio is getting through, a pause takes as long as the backlog needs.
#define PAUSE_FLUSH_MAX_S (120)
//! A hold ends early once the spool is this full (percent of its room), or the pending-gap table
//! this full: well before either has to drop anything.
#define HOLD_SPOOL_BURST_PERCENT (50)
#define HOLD_GAPS_BURST_PERCENT  (75)
//! After a fault restart the spool keeps to the heap for this much uptime. Any failure in the
//! external RAM's driver restarts the watch; this bounds a loop of them to one an hour.
#define SPOOL_RAM_AFTER_FAULT_S (60 * 60)
//! How long after the external RAM refused it is asked again (at the next checkpoint).
#define SPOOL_RAM_RETRY_S (5 * 60)
//! Silence suppression: how the watch decides nobody is talking.
//!
//! Two properties of the measured statistic, both easy to get wrong:
//!
//! 1. It is taken BEFORE voice_speex.c's SPEEX_AUDIO_GAIN (x3) stage, so a threshold here is
//!    three times lower than the level of the audio that ships.
//! 2. It is a MEAN over 320 samples, not a peak. A 3 ms door click inside a 20 ms frame raises
//!    the mean by roughly a seventh of its amplitude. That dilution is what the entry rule below
//!    depends on: transients are attenuated once by the frame average and again by the window.
//!
//! BUG: the entry rule used to require `enter_frames` CONSECUTIVE frames under the threshold and
//! reset the counter to zero on the first frame at or above it. On a wrist that is unsatisfiable,
//! and the feature produced zero suppressed-silence gaps in 88 days of use. The rule is now "at
//! least `quiet_permille` of the last `window_frames`".
//!
//! BUG, and the more expensive one: resume used to be gated on `exit_threshold` (64/96/150), i.e.
//! ABOVE the quiet threshold, plus up to 5 confirming frames. Simulating the shipped constants
//! over 116.5 h of this watch's own recordings (stream FVR) put that at 52% of utterances after a
//! quiet stretch clipped, p95 clip 420 ms, and 206 utterances destroyed outright. Resume and
//! quiet are separate questions and are now separate fields: onset clipping turns out to depend
//! almost entirely on `resume_threshold`, and airtime saved almost entirely on `quiet_threshold`.
//! `resume_threshold` is BELOW `quiet_threshold`, one frame is always enough, and the resuming
//! frame is encoded and sent -- so nothing of the onset is lost. Measured cost of the alternative:
//! requiring 3 or 5 confirming frames moves p90 clip from 300 to 420 to 500 ms.
//!
//! Levels differ mainly in HOW LONG THE ROOM MUST STAY QUIET before the watch stops sending:
//! 20 s / 15 s / 5 s.
//!
//! Thresholds are in HIGH-PASSED units (prv_silence_level).
//!
//! BUG, reported from the wrist as "it's skipping quiet conversations as well": the previous
//! values (20/16, 24/20, 24/22) sat ABOVE the level of ordinary speech on this hardware, so the
//! feature suppressed people talking.
//!
//! The earlier note here said this could not be calibrated from a recording, because the wrist
//! noise the threshold must not measure is sub-40 Hz and Speex discards it. That is true of the
//! RAW level and false of this one: the 20 Hz high-pass above removes the same band the codec
//! does, so what is left is in the band a decoded recording still carries. Replaying
//! `prv_silence_level` over 25.7 h of this watch's own audio (145 segments, decoded, un-gained by
//! the x3 in voice_speex.c, frames labelled speech/non-speech by the app's own word timings):
//!
//!            speech frames    p25  5   p50 10   p75 20   p95 52
//!            non-speech       p25  3   p50  5   p75 13   p95 44
//!
//! The two distributions OVERLAP almost entirely -- speech's p25 is non-speech's p50 -- which is
//! the real finding, and the reason this feature can never be aggressive on this microphone.
//! Against that corpus the old constants cost, per level:
//!
//!            Light        13.2% airtime saved,  6.4% of all speech frames destroyed
//!            Balanced     20.0% airtime saved, 10.9% of all speech frames destroyed
//!            Aggressive   30.5% airtime saved, 18.6% of all speech frames destroyed
//!
//! -- 6.6% / 11.2% / 19.0% of utterances more than half suppressed. The values below were chosen
//! off the same sweep for a cost that rounds to nothing:
//!
//!            Light         1.0% airtime saved, 0.04% of speech frames  (60 onsets in 153,530)
//!            Balanced      2.5% airtime saved, 0.46% of speech frames
//!            Aggressive    4.4% airtime saved, 1.10% of speech frames
//!
//! The saving is small because at this microphone's level there is no operating point where it is
//! large and honest at the same time. That is a fact about a mic mounted on the BACK of the
//! watch, not a tuning failure, and the product's promise -- loss is always explicit, quiet is
//! never silently dropped speech -- is worth more than 12% of radio airtime.
//!
//! One caveat kept deliberately visible: the corpus is post-Speex, so it can only ESTIMATE what
//! the detector sees on live mic samples. If the true level runs higher than the estimate, these
//! thresholds simply fire less often -- the feature degrades toward doing nothing, which is the
//! behaviour it had for its first 88 days. There is no value of that error that makes these
//! constants eat more speech than the ones they replace. The Status screen reports the live level
//! beside the threshold, which settles the scale in ten seconds on a real wrist.
#define SILENCE_MODE_LIGHT_QUIET_THRESHOLD       (8)
#define SILENCE_MODE_LIGHT_RESUME_THRESHOLD      (6)
#define SILENCE_MODE_LIGHT_WINDOW_MS             (20000)
#define SILENCE_MODE_LIGHT_QUIET_PERMILLE        (980)
#define SILENCE_MODE_LIGHT_REARM_MS              (2000)
#define SILENCE_MODE_BALANCED_QUIET_THRESHOLD    (10)
#define SILENCE_MODE_BALANCED_RESUME_THRESHOLD   (8)
#define SILENCE_MODE_BALANCED_WINDOW_MS          (15000)
#define SILENCE_MODE_BALANCED_QUIET_PERMILLE     (980)
#define SILENCE_MODE_BALANCED_REARM_MS           (1000)
#define SILENCE_MODE_AGGRESSIVE_QUIET_THRESHOLD  (12)
#define SILENCE_MODE_AGGRESSIVE_RESUME_THRESHOLD (10)
#define SILENCE_MODE_AGGRESSIVE_WINDOW_MS        (5000)
#define SILENCE_MODE_AGGRESSIVE_QUIET_PERMILLE   (980)
#define SILENCE_MODE_AGGRESSIVE_REARM_MS         (1000)
//! One-pole DC/rumble blocker applied before the mean: y[n] = x[n] - x[n-1] + (A*y[n-1]) >> 15.
//! A = 32440 puts the corner near 20 Hz at 16 kHz, which is below anything a person says and
//! above the wrist noise the threshold must not be measuring.
#define SILENCE_HP_COEFF_Q15 (32440)
//! How long a suppression run must last before it is worth renegotiating the BLE connection
//! interval for.
//!
//! BUG: this was done on the suppression edge itself. At the measured 60-200 suppression episodes
//! an hour that is 120-400 connection-parameter renegotiations an hour, which costs more radio
//! time than the payload the short episodes save. Runs shorter than this simply stay at the
//! streaming interval; the ones long enough to matter still get the relaxed one.
//! Longest arming window any mode asks for, which sizes the ring below (one bit per frame).
#define SILENCE_MODE_MAX_WINDOW_MS                                            \
  (SILENCE_MODE_LIGHT_WINDOW_MS > SILENCE_MODE_BALANCED_WINDOW_MS             \
       ? (SILENCE_MODE_LIGHT_WINDOW_MS > SILENCE_MODE_AGGRESSIVE_WINDOW_MS    \
              ? SILENCE_MODE_LIGHT_WINDOW_MS                                  \
              : SILENCE_MODE_AGGRESSIVE_WINDOW_MS)                            \
       : (SILENCE_MODE_BALANCED_WINDOW_MS > SILENCE_MODE_AGGRESSIVE_WINDOW_MS \
              ? SILENCE_MODE_BALANCED_WINDOW_MS                               \
              : SILENCE_MODE_AGGRESSIVE_WINDOW_MS))
#define SILENCE_WINDOW_MAX_FRAMES \
  (SILENCE_MODE_MAX_WINDOW_MS / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS)

typedef struct {
  bool data_subscribed;
  bool control_subscribed;
  bool authorized;
  uint8_t receiver_id[AUDIO_COMPANION_RECEIVER_ID_BYTES];
  uint8_t granted_proto_version;
  //! RECEIVER_OPTIONS, for this session only: zero until the receiver sends one.
  uint32_t features;
  uint16_t max_hold_seconds;
  //! PRESENCE_REQUEST asked for the changes as well.
  bool presence_changes;
} ReceiverSession;

typedef struct {
  bool pending;
  uint8_t request_token;
  uint8_t proto_version;
  uint8_t receiver_id[AUDIO_COMPANION_RECEIVER_ID_BYTES];
  char name[AUDIO_COMPANION_MAX_RECEIVER_NAME_BYTES + 1];
} ConsentRequest;

typedef struct {
  bool pending;
  uint8_t request_token;
} EnableRequest;

typedef struct {
  //! Level below which a frame counts as quiet, for the entry rule.
  uint32_t quiet_threshold;
  //! Level at or above which suppression ends. BELOW quiet_threshold on purpose: it is the knob
  //! that decides how much speech gets clipped, and it should be as low as the noise floor allows.
  uint32_t resume_threshold;
  //! Trailing window the entry rule looks at, in 20 ms frames.
  uint32_t window_frames;
  //! Fraction of that window (per mille) that must be quiet to suppress.
  uint32_t quiet_permille;
  //! Consecutive quiet frames required before (re-)arming, on top of the window test. Without it
  //! the rule degenerates into a per-frame transmit gate that suppresses the pauses between words
  //! ~2,700 times an hour.
  uint32_t rearm_quiet_frames;
  //! Stationary speech latch: loud share of the detector window, per mille, that latches the
  //! long release; 0 keeps the plain verdict.
  uint32_t latch_loud_permille;
  //! Whole 30 s rechecks a latched release looks back over, and the quiet share it needs.
  uint32_t release_bins;
  uint32_t release_quiet_permille;
} SilenceModeConfig;

//! What the stationary verdict remembers between rechecks for the speech latch. A bin is what
//! the microphone heard between two verdicts: frames, and frames at or above the quiet threshold.
typedef struct {
  bool listening;    //!< the listen timer is timing a listen window, not a recheck
  bool heard_voices; //!< this stretch with the mic on began with a listen window that heard voices
  bool latched;
  bool was_latched; //!< the last stretch with the mic on ended latched
  uint16_t bin_heard;
  uint16_t bin_loud;
  uint16_t bins_heard[STATIONARY_RELEASE_MAX_BINS];
  uint16_t bins_loud[STATIONARY_RELEASE_MAX_BINS];
  uint8_t bins_head;
  uint8_t bins_count;
} StationaryLatch;

static PBL_MUTEX_DEFINE(s_lock);
static bool s_initialized;
static AudioCompanionServiceState s_state = AudioCompanionServiceStateDisabled;
static bool s_enabled;
static ReceiverSession s_session;
static ConsentRequest s_consent;
static EnableRequest s_enable_request;
static AudioCompanionConsentHandler s_consent_handler;
static AudioCompanionEnableHandler s_enable_handler;
static void prv_capture_retry_timer_cb(struct pbl_work *work);
static void prv_catch_up_timer_cb(struct pbl_work *work);
static void prv_consent_timer_cb(struct pbl_work *work);
static void prv_drain_timer_cb(struct pbl_work *work);
static void prv_enable_timer_cb(struct pbl_work *work);
static void prv_power_save_listen_timer_cb(struct pbl_work *work);
static void prv_silence_probe_timer_cb(struct pbl_work *work);
static void prv_wdt_channel_map_timer_cb(struct pbl_work *work);
static struct pbl_delayed_work s_consent_timer = PBL_DELAYED_WORK_INITIALIZER(prv_consent_timer_cb);
static struct pbl_delayed_work s_enable_timer = PBL_DELAYED_WORK_INITIALIZER(prv_enable_timer_cb);

// Stream + capture state
//!
//! Capture intent vs. reality. The mic driver calls prv_mic_data_handler() with its own mutex
//! held, and that handler takes s_lock -- so on the capture path the driver mutex is always
//! acquired *before* s_lock. Calling mic_start()/mic_stop() while holding s_lock takes the same
//! two locks in the opposite order, so any task that did that (dictation from the App task,
//! runlevel/battery changes from KernelMain, the settings UI) could deadlock against KernelBG
//! sitting mid-dispatch. KernelBG then never feeds the task watchdog again and the watch resets
//! ~7 s later with RebootReasonCode_Watchdog.
//!
//! So the state machine only records *intent* (s_owns_mic / s_capture_wanted) under s_lock, and
//! prv_apply_capture() performs the driver calls with s_lock dropped.
//!
//! Since upstream v4.36 every pbl_mutex is recursive, where s_lock used to be a non-recursive
//! PebbleMutex. Re-entering s_lock on one task therefore nests silently instead of deadlocking on
//! the spot, so the lock no longer catches a violation of the "dropped before the driver call"
//! rule by itself -- the ordering above is now a convention the tests enforce
//! (prv_assert_service_lock_not_held in test_audio_companion.c runs on every driver call). Keep it
//! that way: a nested acquire here would let a re-entrant path observe half-applied state instead
//! of stopping, and the failure would surface as a watchdog reset with no obvious cause.
static bool s_owns_mic;       //!< service intends to hold the mic (guarded by s_lock)
static bool s_capture_wanted; //!< intent handed to prv_apply_capture() (guarded by s_lock)
//! Whether recording itself wants the mic, as opposed to a held push-to-talk button. The mic
//! handler only adds frames to the recording when this is set (guarded by s_lock).
static bool s_record_capture;
static bool s_mic_started; //!< driver really started; owned by prv_apply_capture()
//! mic_manager has been told the mic is held for a question; owned by prv_apply_capture().
static bool s_mic_held;
//! Microphone duty accounting, for the diagnostics screen: total milliseconds the driver has been
//! running, plus the uptime at which the current run began (0 while stopped). Owned by
//! prv_apply_capture() like s_mic_started; read under s_lock by the diagnostics getter.
static uint32_t s_mic_on_ms_total;
static uint32_t s_mic_on_since_ms;
static PBL_MUTEX_DEFINE(s_capture_lock); //!< serializes appliers; never held while taking s_lock
//! Desired BLE responsiveness, applied outside s_lock by prv_apply_ble_responsiveness().
static enum pbl_bt_response_time_state s_response_state_desired = PBL_BT_RESPONSE_TIME_MAX;
static uint16_t s_response_period_desired;
static bool s_response_dirty;
//! Guards s_drain_cb_pending alone. The drain timer fires on the NewTimers task, which must never
//! block on s_lock: it is watchdogged itself and runs every other timer in the system, so stalling
//! it is a watchdog reset with everything timer-driven frozen first. This lock is only ever held
//! for a flag read-modify-write, with nothing nested inside it.
static PBL_MUTEX_DEFINE(s_drain_post_lock);
static bool s_stream_active;
static bool s_need_stream_start;
static bool s_stream_resumed;  //!< the pending STREAM_START re-announces an ongoing stream
static bool s_stream_attached; //!< current ready session has been (re)announced the stream
static uint32_t s_stream_id;
static uint32_t s_next_sequence;
static uint64_t s_next_sample_index;
static uint64_t s_stream_start_time_ms;      //!< wall clock captured at stream birth
static uint64_t s_stream_start_monotonic_ms; //!< uptime captured at stream birth
//! Whether recording holds a reference to the shared, reference-counted Speex encoder. Held from a
//! capture start until capture stops, including while another client has taken the mic, so
//! dictation or an app stream ending never frees the encoder under us. Released when capture
//! stops so the encoder's buffers, and the PSRAM they live in, are not kept through mic-off
//! stretches.
static bool s_holds_speex_ref;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
//! Both microphones' samples, interleaved, while capture runs on both. Owned by
//! prv_apply_capture(); written by the mic source only while capture runs.
static int16_t *s_both_mics_buffer;
//! Capture could not start on both, so it runs on one until it next starts or it is time to try
//! again (prv_tend_second_mic_locked).
static bool s_second_mic_failed;
static uint32_t s_second_mic_failed_at_s;
//! The second encoder exists. It is given back while memory is short.
static bool s_second_encoder_ready;
//! Frames since prv_tend_second_mic_locked() last looked.
static uint32_t s_second_mic_frames;
#endif

//! Frees what recording the second microphone takes. The microphone must be stopped: it writes into
//! the buffer.
static void prv_release_second_mic(void) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
  pbl_free(s_both_mics_buffer);
  s_both_mics_buffer = NULL;
  s_second_encoder_ready = false;
  voice_speex_second_deinit();
#endif
}

static void prv_release_speex_ref(void) {
  prv_release_second_mic();
  if (s_holds_speex_ref) {
    s_holds_speex_ref = false;
    voice_speex_deinit();
  }
}

static struct pbl_delayed_work s_drain_timer = PBL_DELAYED_WORK_INITIALIZER(prv_drain_timer_cb);
static struct pbl_delayed_work s_catch_up_timer =
    PBL_DELAYED_WORK_INITIALIZER(prv_catch_up_timer_cb);
static bool s_catch_up_burst;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
static bool s_dual_mic_transfer; //!< a two-microphone clip is being read out
#endif
//! Notifications this drain slice may send; ramps up under backlog, collapses on backpressure.
static uint32_t s_drain_burst_cap = DRAIN_MAX_BATCHES_PER_CALL;
static bool s_drain_cb_pending; //!< a drain callback is queued; coalesces drain posts
static bool s_capture_parked;   //!< capture stopped after offline overflow
//! Tick at which the last frame counted into the stream ended: a pause's gap runs from here to
//! the first frame after it.
static uint64_t s_last_frame_end_ticks;
//! Audio lost to a busy watch and not reported yet, in samples, and when some last was.
static uint32_t s_busy_lost_samples;
static uint32_t s_busy_gap_at_s;
static uint8_t s_pending_resume_gap_reason;
static uint32_t s_last_receiver_activity_ms; //!< uptime of the last control message received
static uint32_t s_offline_since_ms;   //!< uptime capture went offline; 0 while a receiver is ready
static bool s_receiver_presumed_gone; //!< liveness watchdog tripped; treat session as not ready
static struct pbl_delayed_work s_silence_probe_timer =
    PBL_DELAYED_WORK_INITIALIZER(prv_silence_probe_timer_cb);

//! Pending durable marks, oldest first. Only MOMENT_SAVED removes one.
#define MOMENTS_MAX_QUEUED (8)
static AudioCompanionMomentMarkMsg s_moments[MOMENTS_MAX_QUEUED];
static uint8_t s_moments_count;
static uint8_t s_moment_counter;
static bool s_moments_flush_posted;
static uint32_t s_moments_last_sent_ms;
static bool s_moments_sent;
typedef struct PBL_PACKED {
  uint8_t version;
  uint8_t count;
  uint8_t counter;
  AudioCompanionMomentMarkMsg marks[MOMENTS_MAX_QUEUED];
} StoredMomentQueue;
static void prv_moments_post_flush_locked(void);
static bool prv_moments_persist_locked(void);
static void prv_moments_saved_locked(const AudioCompanionMomentSavedMsg *msg);

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
// ---- Push-to-talk state (PROTOCOL.md 4.4), all guarded by s_lock ----

typedef enum {
  PttPhaseIdle = 0,
  //! Button down, hold not yet confirmed: frames are kept on the watch.
  PttPhaseArmed,
  //! The question is live: frames go out as they are encoded.
  PttPhaseLive,
  //! Released: a short tail is still captured before the question ends.
  PttPhaseEnding,
} PttPhase;

//! Room for the pre-roll and anything the transport is slow to take (~1.6 s of Speex frames, 44
//! bytes each with their length at 16.8 kbps).
#define PTT_QUEUE_BYTES (3584)
//! Armed this long (1.5 s) without a commit: the hold went somewhere else.
#define PTT_PRE_ROLL_MAX_FRAMES (75)
//! Keep listening 120 ms past the release: the mic hands frames over a buffer late, and the last
//! syllable is usually in it.
#define PTT_TAIL_FRAMES (6)
//! Under 0.8 s between the commit and the release is a hold that only meant to open Muse, not a
//! question: the screen it opened keeps the conversation it had. Holds of 0.8-0.9 s in all reached
//! Muse as questions under the old 0.3 s; real questions run 2 s and more.
#define PTT_TOO_SHORT_FRAMES (40)
#define PTT_MAX_FRAMES \
  (AUDIO_COMPANION_PTT_MAX_SECONDS * 1000 / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS)
//! Retry pause after the transport refused a push-to-talk notification.
#define PTT_RETRY_MS (30)
//! How long the link stays quick after a question while no answer has finished.
#define PTT_QUIET_LIMIT_MS (90 * 1000)
//! How long the watch waits on a sent question with no word about it before giving up. The
//! receiver ends a question itself (an answer, a failure, or "still working"); this is for one
//! that went silent.
#define PTT_ANSWER_LIMIT_MS (15 * 60 * 1000)
//! Notifications posted while the assistant's screen was closed, taken back when it opens.
#define ASSISTANT_MAX_NOTIFIED (4)

typedef struct {
  PttPhase phase;
  uint8_t turn;
  uint8_t trigger;
  ButtonId button;
  //! Frames captured since the press; the next frame's number.
  uint16_t frames;
  uint16_t commit_frame;
  uint16_t end_frame;
  bool start_pending;
  bool finish_pending;
  uint8_t finish_event;
  uint8_t finish_detail;
  uint16_t finish_frames;
  bool send_posted;
  bool fast_link;
  //! A pick waiting to go out (PTT_EVENT Pick), for `pick_turn`.
  bool pick_pending;
  uint8_t pick_turn;
  uint8_t pick_index;
} PttState;

static PttState s_ptt;
static uint8_t s_ptt_turn_counter;
static uint8_t s_ptt_queue[PTT_QUEUE_BYTES];
static uint16_t s_ptt_queue_head;
static uint16_t s_ptt_queue_used;
static uint16_t s_ptt_queue_frames;
static void prv_ptt_fast_link_timer_cb(struct pbl_work *work);
static void prv_ptt_retry_timer_cb(struct pbl_work *work);
static struct pbl_delayed_work s_ptt_retry_timer =
    PBL_DELAYED_WORK_INITIALIZER(prv_ptt_retry_timer_cb);
static struct pbl_delayed_work s_ptt_fast_link_timer =
    PBL_DELAYED_WORK_INITIALIZER(prv_ptt_fast_link_timer_cb);
//! What the watch shows for the current or last question.
static AudioCompanionAssistantView s_assistant;
//! The exchange shown before the question under way began, until that question is answered or
//! fails (kernel heap, so it costs nothing between questions). A question that comes to nothing
//! gives it back: a hold that only opened the screen never costs the conversation.
static AudioCompanionAssistantView *s_assistant_before;
//! The quiet timer is past the quick-link stage and now waits for the answer limit.
static bool s_ptt_quiet_backstop;
//! The assistant's screen is open: the conversation is read there, not in notifications.
static bool s_assistant_screen_open;
static const AudioCompanionAssistantNotifier *s_assistant_notifier;
static AudioCompanionAssistantMissed s_assistant_notified[ASSISTANT_MAX_NOTIFIED];
static uint8_t s_assistant_notified_count;

static bool prv_ptt_capturing_locked(void);
static void prv_ptt_abandon_locked(uint8_t error);
static void prv_assistant_drop_before_locked(void);
#endif
static bool s_stationary_muted; //!< stationary AND quiet: the mic is off to save the PDM rails
static uint32_t s_stationary_since_ms; //!< uptime the Stationary runlevel was entered; 0 outside it
static StationaryLatch s_stationary_latch;
static struct pbl_delayed_work s_power_save_listen_timer =
    PBL_DELAYED_WORK_INITIALIZER(prv_power_save_listen_timer_cb);
static struct pbl_delayed_work s_capture_retry_timer =
    PBL_DELAYED_WORK_INITIALIZER(prv_capture_retry_timer_cb);
static uint32_t s_capture_retry_delay_ms; //!< backoff for the mic-conflict retry; 0 = disarmed
static bool s_silence_probe_outstanding;  //!< a suppressed-silence probe is awaiting an answer

// Policy inputs
static bool s_mic_conflict_active;
static bool s_receiver_pause_requested; //!< by PAUSE_REQUEST, until RESUME_REQUEST
//! By the receiver flags of its checkpoints (storage); kept apart so that the checkpoints of a
//! paused stream's flush cannot lift a pause the receiver asked for.
static bool s_receiver_flags_pause;
static bool s_low_battery;
static bool s_pause_stationary_enabled;
static bool s_pause_low_power_enabled;
static AudioCompanionSilenceMode s_silence_mode = AudioCompanionSilenceModeLight;
static RunLevel s_runlevel = RunLevel_Normal;
static bool s_error;

// Diagnostics
static uint32_t s_captured_frames;
static uint32_t s_sent_frames;
static uint32_t s_send_backpressure_events;
//! Times a receiver was presumed gone without a disconnect (liveness, or an unanswered probe).
static uint32_t s_receiver_gone_count;
//! Uptime of the last WATCH_STATS, 0 if none this session.
static uint32_t s_stats_last_sent_s;
//! Uptime of the last STREAM_TIME, 0 if none this session.
static uint32_t s_stream_time_last_sent_s;
//! Uptime at which a pause's flush gives up (prv_pause_drain_locked), 0 when none is running.
static uint32_t s_pause_flush_until_s;
//! A stream that is to end once what it holds has gone out (prv_end_stream_after_flush_locked):
//! its stop reason, 0 when none.
static uint8_t s_stream_end_reason;

// Held delivery: the receiver asked for audio at most every max_hold_seconds (RECEIVER_OPTIONS).
static bool s_bursting;           //!< what was held is going out
static bool s_burst_heard;        //!< the receiver has said something since the burst began
static bool s_burst_post_pending; //!< the mic path asked for an early burst
static uint32_t s_hold_armed_s;   //!< max_hold_seconds the hold timer was armed with
static bool s_any_sent;           //!< this stream has sent a frame
static uint32_t s_highest_sent_sequence;
static uint64_t s_burst_started_ms; //!< uptime ms
static uint32_t s_hold_started_s;   //!< uptime s the current hold began, 0 when not holding
static uint32_t s_bursts;           //!< since boot
static uint32_t s_longest_burst_ms; //!< since boot
static uint32_t s_longest_hold_s;   //!< since boot
static void prv_hold_timer_cb(struct pbl_work *work);
static struct pbl_delayed_work s_hold_timer = PBL_DELAYED_WORK_INITIALIZER(prv_hold_timer_cb);
//! The bound receiver has said it places audio by STREAM_TIME. Outlives the link: it is while the
//! receiver is away that audio waits, and only such a receiver can place what waited.
static bool s_receiver_places_by_stream_time;
//! The receiver wants the second microphone too (RECEIVER_OPTIONS). Outlives the session as the
//! line above does, so a phone out of range does not restart the microphone.
static bool s_receiver_wants_second_mic;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL
static bool s_spool_holds_ram;  //!< the spool's chunks are in the external RAM, which we keep on
//! Uptime from which it may be asked again after it would not power on or attach, 0 when it has
//! not refused. A stream can last for days, so one bad moment must not decide for all of it.
static uint32_t s_spool_ram_retry_s;
//! Uptime from which the spool may use the external RAM: 0 after a clean restart,
//! SPOOL_RAM_AFTER_FAULT_S after a fault restart, never until this boot's reason is known.
static uint32_t s_spool_ram_from_s = UINT32_MAX;
#endif
static uint32_t s_mic_conflicts;
static uint32_t s_suppressed_silence_frames;
static uint32_t s_loss_alerts_posted;
static uint32_t s_alert_baseline_dropped;
static uint32_t s_last_alert_uptime_s;
static uint32_t s_offline_baseline_dropped;
static bool s_silence_suppressing;
static uint32_t s_silence_gap_frames;
static uint32_t s_silence_gap_first_sequence;
static uint64_t s_silence_gap_first_sample_index;
//! Number of suppression runs started since init, and the mean-abs of the most recent frame.
//! Both exist to be READ: the counter above was recorded for three months and never displayed
//! anywhere, so nobody could tell a detector that was working from one that could not fire.
static uint32_t s_silence_runs;
static uint32_t s_silence_last_level; //!< high-passed mean-abs of the most recent frame
//! Raw (not high-passed) mean-abs of the same frame, kept ONLY so a person can read both numbers
//! off the watch. Simulation against 116.5 h of these recordings could not reconcile the observed
//! "never fires" with the thresholds by a factor of 9 (19 dB), and sub-40 Hz wrist noise -- which
//! Speex discards, so no recording can show it -- is the leading explanation. Two numbers side by
//! side in Settings settle it in one glance. It costs two instructions per sample inside a loop
//! that already loads every sample.
static uint32_t s_silence_last_raw_level;
static uint32_t s_silence_quiet_run; //!< consecutive quiet frames, for the re-arm hangover
static int32_t s_silence_hp_x1;      //!< one-pole high-pass memory: previous input sample
static int32_t s_silence_hp_y_q8;    //!< ...and previous output, held in Q8 (see below)

//! Trailing "was this frame quiet" ring for the entry rule, one bit per 20 ms frame, plus the
//! running population count so the test is O(1) per frame rather than a rescan. 32 bytes of .bss
//! for the longest window any mode configures.
static uint8_t s_silence_window_bits[(SILENCE_WINDOW_MAX_FRAMES + 7) / 8];
static uint16_t s_silence_window_head;   //!< next bit index to overwrite
static uint16_t s_silence_window_filled; //!< frames seen since the last re-arm, capped at window
static uint16_t s_silence_window_quiet;  //!< quiet frames currently inside the window

static void prv_battery_state_changed(void *data, void *context);
static struct pbl_wire_subscriber s_battery_subscriber = {
  .chan = &battery_state_chan,
  .fn = prv_battery_state_changed,
};

// Reboot flight recorder (cached copy of the persisted ring; populated once at boot).
static AudioCompanionRebootTrace s_reboot_trace;
static bool s_reboot_trace_recorded;
//! The fault-loop guard turned background audio off at this boot (reported in Info).
static bool s_stood_down_at_boot;

static void prv_reevaluate_locked(void);
static void prv_send_watch_stats_locked(AudioCompanionWatchStatsReason reason, bool force);
static void prv_send_stream_time_locked(bool force);
static bool prv_hold_wanted_locked(void);
static bool prv_holding_locked(void);
static bool prv_only_a_tail_waits_locked(void);
static void prv_update_hold_locked(void);
static void prv_begin_burst_locked(void);
static void prv_begin_burst_system_task_cb(void *data);
static bool prv_end_stream_after_flush_locked(uint8_t stop_reason);
static void prv_finish_flush_locked(void);
static void prv_end_stream_locked(uint8_t stop_reason);
static void prv_update_spool_backing_locked(void);
static void prv_drain_system_task_cb(void *data);
static void prv_post_drain_cb(void);
static void prv_start_drain_timer_locked(void);
static void prv_stop_drain_timer_locked(void);
static void prv_arm_silence_probe_locked(uint32_t delay_ms);
static void prv_stop_silence_probe_locked(void);
static void prv_arm_power_save_listen_locked(uint32_t delay_ms);
static void prv_stop_power_save_listen_locked(void);
static void prv_arm_capture_retry_locked(void);
static void prv_stop_capture_retry_locked(void);
static void prv_update_stationary_mute_locked(void);
static void prv_update_ble_responsiveness_locked(void);
static void prv_apply_pending(void);
static const SilenceModeConfig *prv_silence_mode_config(AudioCompanionSilenceMode mode);
static bool prv_room_is_quiet_locked(void);
static bool prv_stationary_verdict_locked(void);

// ---- Small helpers ----

static uint32_t prv_uptime_ms(void) {
  return time_get_uptime_seconds() * 1000;
}

static uint64_t prv_wall_clock_ms(void) {
  return pbl_realtime_ms();
}

static bool prv_session_ready_locked(void) {
  return s_session.authorized && s_session.data_subscribed && !s_receiver_presumed_gone;
}

//! Background capture only runs at RunLevel_Normal. Stationary and LowPower pause unconditionally
//! (deliberate: the pause is not user-overridable), and BareMinimum / FirmwareUpdate must stop the
//! mic too -- those runlevels are entered for panics, factory resets and firmware updates, where
//! holding the mic and the Speex encoder open is exactly the wrong thing to do.
//! Which runlevels take the microphone away.
//!
//! Three of the four are not negotiable and pause unconditionally: BareMinimum is the panic/reset
//! path, FirmwareUpdate must not contend for anything, LowPower is genuine critical battery.
//!
//! RunLevel_Stationary is the interesting one, and it is worth keeping: the Session 17 battery
//! audit found that stopping the microphone is the single largest win available to us, because
//! mic_start() holds continuous PDM capture, buffers, clocks and PMIC rails that silence
//! suppression cannot release — suppression only saves the encoder and the radio. So stationary
//! pausing stays ON, automatically, with no setting.
//!
//! What it must not do is trust wrist motion ALONE. The stationary service engages after thirty
//! minutes without meaningful movement off the charger, and for a background audio recorder that
//! describes a meeting, a lecture, a film — sitting still is not the same as nothing being said,
//! and the watch was switching its microphone off through exactly the recordings this product
//! exists to make. Worse, nothing brought it back: stationary only ends on a shake or a button.
//!
//! So the gate asks for the OTHER half of the evidence, which the watch already computes. Pause
//! only when the wrist is still AND the room is quiet — `s_silence_suppressing`, the voice
//! detector that is already deciding, frame by frame, whether anyone is speaking. Still and quiet
//! is a nightstand, and the mic should stop. Still and talking is a meeting, and it must not.
//!
//! `prv_arm_power_save_listen_locked()` supplies the way back: while muted for stationary the
//! watch briefly reopens the microphone on a slow cadence, so a conversation that starts while
//! the wrist stays still is picked up within a couple of minutes instead of never.
static bool prv_power_save_active_locked(void) {
  switch (s_runlevel) {
    case RunLevel_BareMinimum:
    case RunLevel_FirmwareUpdate:
    case RunLevel_LowPower:
      return true;
    case RunLevel_Stationary:
      return s_stationary_muted;
    default:
      return false;
  }
}

//! Decides, for the stationary runlevel only, whether we are currently muted.
//!
//! Split from the gate above so the listen probe can flip it without the gate needing to know
//! anything about timers. Called on every runlevel change and at the end of each listen window.
//!
//! Note the coupling this creates, which is deliberate but worth knowing: with Skip Silence set
//! to Off the detector never suppresses, so the stationary mute never engages either and the
//! microphone runs through every still moment. Off costs battery for exactly the reason it is
//! safe — the watch has no evidence the room is empty, so it does not act as if it were.
static void prv_update_stationary_mute_locked(void) {
  if (s_runlevel != RunLevel_Stationary) {
    if (s_stationary_muted) {
      s_stationary_muted = false;
    }
    memset(&s_stationary_latch, 0, sizeof(s_stationary_latch));
    prv_stop_power_save_listen_locked();
    return;
  }
  // Quiet as well as still: mute and start the slow listen cadence. Speech in the room means this
  // is a false positive for "nothing worth recording", so keep capturing and check again later.
  s_stationary_muted = prv_stationary_verdict_locked();
  prv_arm_power_save_listen_locked(s_stationary_muted ? POWER_SAVE_LISTEN_INTERVAL_MS
                                                      : POWER_SAVE_RECHECK_MS);
}

static const SilenceModeConfig *prv_silence_mode_config(AudioCompanionSilenceMode mode) {
  static const SilenceModeConfig s_configs[] = {
    [AudioCompanionSilenceModeLight] =
        {
          .quiet_threshold = SILENCE_MODE_LIGHT_QUIET_THRESHOLD,
          .resume_threshold = SILENCE_MODE_LIGHT_RESUME_THRESHOLD,
          .window_frames = SILENCE_MODE_LIGHT_WINDOW_MS / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS,
          .quiet_permille = SILENCE_MODE_LIGHT_QUIET_PERMILLE,
          .rearm_quiet_frames =
              SILENCE_MODE_LIGHT_REARM_MS / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS,
          .latch_loud_permille = SILENCE_MODE_LIGHT_LATCH_LOUD_PERMILLE,
          .release_bins = SILENCE_MODE_LIGHT_RELEASE_BINS,
          .release_quiet_permille = SILENCE_MODE_LIGHT_RELEASE_QUIET_PERMILLE,
        },
    [AudioCompanionSilenceModeBalanced] =
        {
          .quiet_threshold = SILENCE_MODE_BALANCED_QUIET_THRESHOLD,
          .resume_threshold = SILENCE_MODE_BALANCED_RESUME_THRESHOLD,
          .window_frames =
              SILENCE_MODE_BALANCED_WINDOW_MS / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS,
          .quiet_permille = SILENCE_MODE_BALANCED_QUIET_PERMILLE,
          .rearm_quiet_frames =
              SILENCE_MODE_BALANCED_REARM_MS / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS,
          .latch_loud_permille = SILENCE_MODE_BALANCED_LATCH_LOUD_PERMILLE,
          .release_bins = SILENCE_MODE_BALANCED_RELEASE_BINS,
          .release_quiet_permille = SILENCE_MODE_BALANCED_RELEASE_QUIET_PERMILLE,
        },
    [AudioCompanionSilenceModeAggressive] = {
      .quiet_threshold = SILENCE_MODE_AGGRESSIVE_QUIET_THRESHOLD,
      .resume_threshold = SILENCE_MODE_AGGRESSIVE_RESUME_THRESHOLD,
      .window_frames =
          SILENCE_MODE_AGGRESSIVE_WINDOW_MS / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS,
      .quiet_permille = SILENCE_MODE_AGGRESSIVE_QUIET_PERMILLE,
      .rearm_quiet_frames =
          SILENCE_MODE_AGGRESSIVE_REARM_MS / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS,
      .latch_loud_permille = SILENCE_MODE_AGGRESSIVE_LATCH_LOUD_PERMILLE,
      .release_bins = SILENCE_MODE_AGGRESSIVE_RELEASE_BINS,
      .release_quiet_permille = SILENCE_MODE_AGGRESSIVE_RELEASE_QUIET_PERMILLE,
    },
  };
  _Static_assert(SILENCE_MODE_LIGHT_RELEASE_BINS <= STATIONARY_RELEASE_MAX_BINS &&
                     SILENCE_MODE_BALANCED_RELEASE_BINS <= STATIONARY_RELEASE_MAX_BINS &&
                     SILENCE_MODE_AGGRESSIVE_RELEASE_BINS <= STATIONARY_RELEASE_MAX_BINS,
                 "the release looks back further than its ring holds");
  _Static_assert(
      SILENCE_MODE_LIGHT_RESUME_THRESHOLD <= SILENCE_MODE_LIGHT_QUIET_THRESHOLD &&
          SILENCE_MODE_BALANCED_RESUME_THRESHOLD <= SILENCE_MODE_BALANCED_QUIET_THRESHOLD &&
          SILENCE_MODE_AGGRESSIVE_RESUME_THRESHOLD <= SILENCE_MODE_AGGRESSIVE_QUIET_THRESHOLD,
      "resume_threshold above quiet_threshold clips speech for no saving");
  if (mode <= AudioCompanionSilenceModeOff || mode >= AudioCompanionSilenceModeCount) {
    return NULL;
  }
  return &s_configs[mode];
}

//! Empty the trailing window. Called whenever suppression ends or capture restarts, which is what
//! makes re-entry cost a full fresh window of real audio.
//!
//! That is the flap guard. Exit is instant by design (no clipped speech), so without it a single
//! loud frame inside a quiet room would leave the window still 99% quiet, re-enter on the very
//! next frame, and produce an endless stream of one-frame gap records — each of which also
//! renegotiates the BLE connection interval (prv_update_ble_responsiveness_locked). Requiring the
//! window to refill bounds a suppression run, and therefore that renegotiation, to at most one
//! per arming window.
static void prv_silence_window_reset_locked(void) {
  s_silence_quiet_run = 0;
  if (s_silence_window_filled == 0) {
    return; // already empty; this runs on the 50 Hz mic path with Skip Silence off
  }
  memset(s_silence_window_bits, 0, sizeof(s_silence_window_bits));
  s_silence_window_head = 0;
  s_silence_window_filled = 0;
  s_silence_window_quiet = 0;
}

//! The window plus the high-pass memory. Only for the points where the audio itself stops (capture
//! stopping, a stream beginning): clearing the filter mid-stream would inject a transient of its
//! own into the very measurement it feeds.
static void prv_silence_detector_reset_locked(void) {
  prv_silence_window_reset_locked();
  s_silence_hp_x1 = 0;
  s_silence_hp_y_q8 = 0;
}

//! Record one frame's verdict. O(1): evict one bit, store one bit, adjust one counter.
static void prv_silence_window_push_locked(bool quiet, uint32_t window_frames) {
  if (s_silence_window_filled > window_frames || s_silence_window_head >= window_frames) {
    // The window shrank under us -- a mode change that did not reset. The bits are still there but
    // they no longer mean what the new configuration would read them to mean, so start over rather
    // than arm on a count collected under a different rule.
    prv_silence_window_reset_locked();
  }
  const uint16_t head = s_silence_window_head;
  uint8_t *const byte = &s_silence_window_bits[head >> 3];
  const uint8_t mask = (uint8_t)(1u << (head & 7));
  if (s_silence_window_filled >= window_frames) {
    if (*byte & mask) {
      s_silence_window_quiet--;
    }
  } else {
    s_silence_window_filled++;
  }
  if (quiet) {
    *byte = (uint8_t)(*byte | mask);
    s_silence_window_quiet++;
  } else {
    *byte = (uint8_t)(*byte & (uint8_t)~mask);
  }
  s_silence_window_head = (uint16_t)(((head + 1u) >= window_frames) ? 0u : (head + 1u));
}

//! Integer-only fraction test: quiet/window >= permille/1000, with no division and no overflow
//! (window <= 250 frames, permille <= 1000, so the products stay well inside uint32_t).
static bool prv_silence_window_armed_locked(const SilenceModeConfig *config) {
  if (s_silence_window_filled < config->window_frames) {
    return false;
  }
  return ((uint32_t)s_silence_window_quiet * 1000u) >=
         (config->window_frames * config->quiet_permille);
}

//! Quiet fraction of the window so far, per mille, for the diagnostics readout.
static uint16_t prv_silence_window_permille_locked(void) {
  if (s_silence_window_filled == 0) {
    return 0;
  }
  return (uint16_t)(((uint32_t)s_silence_window_quiet * 1000u) / s_silence_window_filled);
}

//! "Is this room quiet", for the stationary power-save mute only.
//!
//! Narrower than the suppression question, deliberately. Suppression must not stop transmitting
//! until it is very sure, so its window runs 5-20 s; the mute only has to decide whether to sleep
//! the microphone for one listen interval, and being wrong costs at most that interval of a
//! conversation which the next listen window then picks up. So it judges the same threshold at the
//! same 98% bar over however much the listen window actually heard -- which keeps the microphone
//! on for 6 s of every 2 minutes instead of 22.
//! The quiet bar the stationary verdict applies right now: the mode's own bar at first, stepping
//! down with time spent still (see STATIONARY_VERDICT_RELAX_*). Never above the mode's bar, so a
//! mode that already asks for less is not made stricter by this.
static uint32_t prv_stationary_quiet_permille_locked(const SilenceModeConfig *config) {
  uint32_t permille = config->quiet_permille;
  if (s_stationary_since_ms != 0) {
    const uint32_t still_ms = prv_uptime_ms() - s_stationary_since_ms;
    if (still_ms >= STATIONARY_VERDICT_RELAX_2_MS) {
      permille = PBL_MIN(permille, STATIONARY_VERDICT_RELAX_2_PERMILLE);
    } else if (still_ms >= STATIONARY_VERDICT_RELAX_1_MS) {
      permille = PBL_MIN(permille, STATIONARY_VERDICT_RELAX_1_PERMILLE);
    }
  }
  return permille;
}

static bool prv_room_is_quiet_locked(void) {
  const SilenceModeConfig *config = prv_silence_mode_config(s_silence_mode);
  if (!config) {
    return false; // Skip Silence off: no evidence, so never sleep the microphone on a guess
  }
  if (s_silence_suppressing) {
    return true;
  }
  if (s_silence_window_filled < POWER_SAVE_LISTEN_MIN_FRAMES) {
    return false;
  }
  return ((uint32_t)s_silence_window_quiet * 1000u) >=
         ((uint32_t)s_silence_window_filled * prv_stationary_quiet_permille_locked(config));
}

//! One frame for the speech latch's current bin. Stationary only, so a bin never outgrows its
//! counters between two verdicts.
static void prv_stationary_count_frame_locked(bool loud) {
  if (s_runlevel != RunLevel_Stationary || s_stationary_latch.bin_heard == UINT16_MAX) {
    return;
  }
  s_stationary_latch.bin_heard++;
  if (loud) {
    s_stationary_latch.bin_loud++;
  }
}

static void prv_stationary_push_bin_locked(void) {
  StationaryLatch *const latch = &s_stationary_latch;
  latch->bins_heard[latch->bins_head] = latch->bin_heard;
  latch->bins_loud[latch->bins_head] = latch->bin_loud;
  latch->bins_head = (uint8_t)((latch->bins_head + 1u) % STATIONARY_RELEASE_MAX_BINS);
  if (latch->bins_count < STATIONARY_RELEASE_MAX_BINS) {
    latch->bins_count++;
  }
  latch->bin_heard = 0;
  latch->bin_loud = 0;
}

//! A listen window is opening: its verdict, and any release after it, count from here.
static void prv_stationary_listen_opening_locked(void) {
  StationaryLatch *const latch = &s_stationary_latch;
  latch->listening = true;
  latch->bin_heard = 0;
  latch->bin_loud = 0;
  latch->bins_head = 0;
  latch->bins_count = 0;
}

//! At least `latch_loud_permille` of what the detector's window holds is at or above the quiet
//! threshold: people are talking, not a breath between two quiet stretches.
static bool prv_stationary_window_loud_locked(const SilenceModeConfig *config) {
  const uint32_t filled = s_silence_window_filled;
  if (filled < POWER_SAVE_LISTEN_MIN_FRAMES) {
    return false;
  }
  return (filled - s_silence_window_quiet) * 1000u >= filled * config->latch_loud_permille;
}

//! The latched release: the last `release_bins` rechecks were all heard, nearly frame for frame,
//! and at most (1000 - release_quiet_permille) of their frames were loud.
static bool prv_stationary_release_quiet_locked(const SilenceModeConfig *config) {
  const StationaryLatch *const latch = &s_stationary_latch;
  const uint32_t bins = config->release_bins;
  if (bins == 0 || latch->bins_count < bins) {
    return false;
  }
  uint32_t heard = 0;
  uint32_t loud = 0;
  for (uint32_t i = 0; i < bins; i++) {
    const uint32_t j =
        (latch->bins_head + STATIONARY_RELEASE_MAX_BINS - 1u - i) % STATIONARY_RELEASE_MAX_BINS;
    heard += latch->bins_heard[j];
    loud += latch->bins_loud[j];
  }
  const uint32_t recheck_frames = POWER_SAVE_RECHECK_MS / AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS;
  if (heard + STATIONARY_RELEASE_SLACK_FRAMES < bins * recheck_frames) {
    return false;
  }
  return loud * 1000u <= heard * (1000u - config->release_quiet_permille);
}

//! The stationary mute's verdict, each time the listen timer finds the microphone on: at the end
//! of a listen window, on a 30 s recheck, and on entering Stationary. The speech latch (see
//! SILENCE_MODE_*_LATCH_*) sits on top of prv_room_is_quiet_locked().
static bool prv_stationary_verdict_locked(void) {
  StationaryLatch *const latch = &s_stationary_latch;
  const SilenceModeConfig *config = prv_silence_mode_config(s_silence_mode);
  const bool window_closed = latch->listening;
  latch->listening = false;
  prv_stationary_push_bin_locked();
  if (!config || config->latch_loud_permille == 0) {
    return prv_room_is_quiet_locked();
  }
  bool quiet;
  if (window_closed) {
    quiet = prv_room_is_quiet_locked();
    if (!quiet) {
      latch->heard_voices = true;
      latch->latched = latch->was_latched;
    }
  } else if (latch->heard_voices) {
    if (!latch->latched && prv_stationary_window_loud_locked(config)) {
      latch->latched = true;
      PBL_LOG_DBG("Audio companion: stationary mute latched on speech");
    }
    quiet =
        latch->latched ? prv_stationary_release_quiet_locked(config) : prv_room_is_quiet_locked();
  } else {
    quiet = prv_room_is_quiet_locked();
  }
  if (quiet) {
    latch->was_latched = latch->latched;
    latch->latched = false;
    latch->heard_voices = false;
  }
  return quiet;
}

//! End the current suppression run WITHOUT touching the trailing window.
//!
//! The window deliberately survives a resume. A cough or a door then costs only the frames it
//! occupies plus `rearm_quiet_frames`, rather than a whole fresh 15-20 s window -- which on this
//! corpus is the difference between 1.6 and 4.2 hours of long suppression episodes. The full
//! detector reset belongs where capture actually stops (prv_stop_capture_locked) and where a
//! stream begins, because that is where the audio it describes goes away.
static void prv_end_silence_run_locked(void) {
  const bool was_suppressing = s_silence_suppressing;
  s_silence_suppressing = false;
  s_silence_gap_frames = 0;
  s_silence_gap_first_sequence = 0;
  s_silence_gap_first_sample_index = 0;
  if (was_suppressing) {
    prv_stop_silence_probe_locked();
    prv_update_ble_responsiveness_locked();
  }
}

static void prv_reset_silence_suppression_locked(void) {
  prv_end_silence_run_locked();
  prv_silence_detector_reset_locked();
}

static void prv_record_silence_gap_locked(void) {
  if (!s_silence_suppressing || s_silence_gap_frames == 0) {
    prv_end_silence_run_locked();
    return;
  }
  audio_companion_spool_record_gap(s_silence_gap_first_sequence, s_silence_gap_frames,
                                   s_silence_gap_first_sample_index,
                                   AudioCompanionGapReasonSilenceSuppressed);
  // Suppressed silence intentionally has no receiver traffic. Re-arm liveness when traffic
  // resumes so the receiver gets a fresh window to persist and checkpoint the next notification.
  s_last_receiver_activity_ms = prv_uptime_ms();
  prv_end_silence_run_locked();
}

//! Mean absolute level of one frame, after a one-pole high-pass.
//!
//! The high-pass is not cosmetic. Without it the detector measures whatever the wrist is doing --
//! arm movement, sleeve contact, body-conducted thump, all of it below 40 Hz at PDM digital gain
//! 90 -- and none of that survives Speex, so it is invisible in every recording we have and no
//! threshold derived from one is meaningful. Simulation over 116.5 h could not reconcile "fires
//! zero times at threshold 40" with the decoded audio by a factor of 9 (19 dB), and this is the
//! leading explanation. y[n] = x[n] - x[n-1] + (A * y[n-1]) >> 15, ~20 Hz corner at 16 kHz.
//!
//! The raw mean is accumulated in the same pass (two extra instructions per sample, no second
//! load) purely so the watch can show both numbers and settle that question on a real wrist.
static uint32_t prv_silence_level(const int16_t *samples, size_t sample_count,
                                  uint32_t *raw_mean_out) {
  int32_t x1 = s_silence_hp_x1;
  int32_t y_q8 = s_silence_hp_y_q8;
  uint32_t sum_q4 = 0;
  uint32_t raw_sum = 0;
  for (size_t i = 0; i < sample_count; i++) {
    const int32_t x = samples[i];
    // Whole-integer state would LATCH here, which is the same class of bug as the one this whole
    // change exists to fix. With y held as a plain int and a pole at 0.99, `(A * y) >> 15` is an
    // arithmetic shift: it floors, so for y = -99 it returns -99 and the filter never decays. A
    // single negative-going DC step -- an arm dropping to a desk -- would pin the reported level
    // at ~99, five times the quiet threshold, for the rest of the session. Q8 state plus a
    // truncating divide decays to zero from either sign.
    y_q8 = (int32_t)(((x - x1) * 256) + (int32_t)(((int64_t)SILENCE_HP_COEFF_Q15 * y_q8) / 32768));
    x1 = x;
    const int32_t magnitude = (y_q8 < 0) ? -y_q8 : y_q8;
    sum_q4 += (uint32_t)magnitude >> 4; // Q4: 320 x (2^24 >> 4) still leaves 12x uint32 headroom
    raw_sum += (x < 0) ? (uint32_t)-x : (uint32_t)x;
  }
  s_silence_hp_x1 = x1;
  s_silence_hp_y_q8 = y_q8;
  if (raw_mean_out) {
    *raw_mean_out = sample_count ? (raw_sum / sample_count) : 0;
  }
  return sample_count ? ((sum_q4 / sample_count) >> 4) : 0;
}

static bool prv_maybe_suppress_silence_locked(const int16_t *samples, size_t sample_count,
                                              bool *out_schedule_drain) {
  const SilenceModeConfig *config = prv_silence_mode_config(s_silence_mode);
  if (!config) {
    if (s_silence_suppressing && out_schedule_drain) {
      *out_schedule_drain = true;
    }
    prv_record_silence_gap_locked();
    return false;
  }

  const uint32_t level = prv_silence_level(samples, sample_count, &s_silence_last_raw_level);
  s_silence_last_level = level;
  const bool quiet = (level < config->quiet_threshold);
  s_silence_quiet_run = quiet ? (s_silence_quiet_run + 1) : 0;
  prv_stationary_count_frame_locked(!quiet);

  if (s_silence_suppressing) {
    if (level >= config->resume_threshold) {
      // One frame is always enough, and THIS frame is encoded and sent -- so the only speech at
      // risk is whatever preceded the first frame above resume_threshold. Requiring confirmation
      // frames instead measured at 300-500 ms of p90 onset clipping.
      prv_record_silence_gap_locked();
      // The window keeps running across the resume; feed it this frame and carry on.
      prv_silence_window_push_locked(quiet, config->window_frames);
      if (out_schedule_drain) {
        *out_schedule_drain = true;
      }
      return false;
    }
  } else {
    // The window only ever describes audio we actually sent, so it is not fed while suppressing.
    prv_silence_window_push_locked(quiet, config->window_frames);
    // Never arm on a frame we would then suppress: that would clip 20 ms for nothing. Redundant
    // while every mode's rearm_quiet_frames is at least 1 (a loud frame zeroes the run), and kept
    // because a mode that ever set it to 0 would otherwise silently start clipping.
    if (!quiet || s_silence_quiet_run < config->rearm_quiet_frames ||
        !prv_silence_window_armed_locked(config)) {
      return false;
    }
    s_silence_suppressing = true;
    s_silence_runs++;
    s_silence_gap_frames = 0;
    s_silence_gap_first_sequence = s_next_sequence;
    s_silence_gap_first_sample_index = s_next_sample_index;
    PBL_LOG_DBG("Audio companion: suppressing silence (mode %u, level %" PRIu32 "/%" PRIu32
                " hp/raw, quiet < %" PRIu32 ")",
                (unsigned)s_silence_mode, level, s_silence_last_raw_level, config->quiet_threshold);
    if (out_schedule_drain) {
      // The mic path cannot touch the transport itself (it holds the mic driver mutex). Posting a
      // drain hands the bookkeeping -- standing the drain timer down, arming the silence probe --
      // to the system task.
      *out_schedule_drain = true;
    }
  }

  s_next_sequence++;
  s_next_sample_index += sample_count;
  s_captured_frames++;
  s_suppressed_silence_frames++;
  s_silence_gap_frames++;
  return true;
}

//! Mark the receiver as alive: called whenever a control message or a fresh subscription
//! arrives. Clears a tripped liveness watchdog.
static void prv_note_receiver_activity_locked(void) {
  s_last_receiver_activity_ms = prv_uptime_ms();
  s_burst_heard = true;
  s_offline_since_ms = 0;
  // BUG: this used to assign TIMER_INVALID_ID to the power-save listen and capture-retry handles.
  // That does not stop a timer, it forgets one. The timer stayed scheduled and its slot in
  // task_timer.c's fixed pool was never returned, while the next arm allocated a fresh slot with
  // new_timer_create(); pool exhaustion there is a PBL_ASSERTN, so a watch that entered
  // RunLevel_Stationary often enough would eventually panic on a timer allocation. The receiver
  // talks to us every 0.5-2 s while streaming, so this ran constantly. Stop the retry properly.
  prv_stop_capture_retry_locked();
  // The stationary mute is deliberately NOT cleared here. It is a statement about the room (still
  // AND quiet), not about the phone, and clearing it without re-arming the listen cadence left
  // the state machine stranded: unmuted, no timer, and nothing to re-ask until the runlevel
  // happened to change again.
  s_receiver_presumed_gone = false;
  if (s_silence_probe_outstanding) {
    // The probe did its job: the receiver was asleep, not gone. Go back to the long cadence.
    s_silence_probe_outstanding = false;
    if (s_silence_suppressing) {
      prv_arm_silence_probe_locked(SILENCE_PROBE_INTERVAL_MS);
    }
  }
}

static void prv_notify_control_locked(const uint8_t *data, size_t length) {
  if (!s_session.control_subscribed) {
    return;
  }
  pbl_bt_audio_companion_notify_control(data, length);
}

static void prv_send_state_changed_locked(void) {
  uint8_t buf[sizeof(AudioCompanionStateChangedMsg)];
  const size_t len =
      audio_companion_protocol_build_state_changed(buf, sizeof(buf), (uint8_t)s_state);
  prv_notify_control_locked(buf, len);
}

static void prv_cancel_catch_up_burst_locked(void) {
  if (s_catch_up_burst) {
    s_catch_up_burst = false;
    pbl_delayed_work_cancel(&s_catch_up_timer);
  }
}

//! Record the responsiveness the current state wants. The driver call itself takes bt_lock, which
//! the BT stack can hold for seconds, and s_lock must not be held across it -- see
//! prv_apply_ble_responsiveness().
static void prv_update_ble_responsiveness_locked(void) {
  enum pbl_bt_response_time_state state = PBL_BT_RESPONSE_TIME_MAX;
  uint16_t period = 0;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  if (s_ptt.fast_link) {
    // A question is out: its audio should leave at once and its answer arrive without waiting
    // out slave latency (up to ~0.3 s per write on an idle link: 60 ms with latency 4).
    state = PBL_BT_RESPONSE_TIME_MIN;
    period = PBL_BT_RESPONSE_TIME_FOREVER;
  } else
#endif
      if (s_state == AudioCompanionServiceStateStreaming && s_catch_up_burst) {
    state = PBL_BT_RESPONSE_TIME_MIN;
    period = PBL_BT_RESPONSE_TIME_FOREVER; // s_catch_up_timer takes it back
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
  if (s_dual_mic_transfer) {
    state = PBL_BT_RESPONSE_TIME_MIN;
    period = PBL_BT_RESPONSE_TIME_FOREVER; // the end of the transfer takes it back
  }
#endif
  if (state != s_response_state_desired || period != s_response_period_desired) {
    s_response_state_desired = state;
    s_response_period_desired = period;
    s_response_dirty = true;
  }
}

//! Push the recorded responsiveness to the BT driver with s_lock released.
//!
//! pbl_bt_audio_companion_set_response_time() takes bt_lock, a global the BT stack holds across
//! HCI round trips and bonding flash I/O. Holding s_lock across that is what makes s_lock a
//! multi-second lock, and s_lock is on the watchdog-critical path: the drain timer callback runs
//! on the NewTimers task, which is watchdogged itself and runs every other timer. Stall it on
//! s_lock and the watch resets -- which is the reset this feature has been causing.
static void prv_apply_ble_responsiveness(void) {
  if (!s_initialized) {
    return;
  }
  for (;;) {
    pbl_mutex_lock(&s_lock, PBL_FOREVER);
    const bool dirty = s_response_dirty;
    const enum pbl_bt_response_time_state state = s_response_state_desired;
    const uint16_t period = s_response_period_desired;
    s_response_dirty = false;
    pbl_mutex_unlock(&s_lock);

    if (!dirty) {
      return;
    }
    pbl_bt_audio_companion_set_response_time(state, period);
  }
}

static void prv_arm_catch_up_timer_locked(void) {
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_catch_up_timer,
                              PBL_MSEC(PBL_BT_MIN_LATENCY_MODE_TIMEOUT_AUDIO_SECS * 1000));
}

//! BUG: the fast link used to end here whatever still waited. With both microphones a burst of
//! held audio takes longer than that, and the rest went out on the relaxed link, at times slower
//! than it was recorded: a backlog of five minutes grew to fourteen within half an hour.
static void prv_catch_up_timer_cb(struct pbl_work *work) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_catch_up_burst) {
    if (prv_session_ready_locked() && !prv_only_a_tail_waits_locked()) {
      prv_arm_catch_up_timer_locked();
    } else {
      s_catch_up_burst = false;
      prv_update_ble_responsiveness_locked();
    }
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

static void prv_begin_catch_up_burst_locked(void) {
  if (s_catch_up_burst) {
    return;
  }
  s_catch_up_burst = true;
  prv_update_ble_responsiveness_locked();
  prv_arm_catch_up_timer_locked();
}

static void prv_set_state_locked(AudioCompanionServiceState state) {
  if (s_state == state) {
    return;
  }
  if (state != AudioCompanionServiceStateStreaming) {
    prv_cancel_catch_up_burst_locked();
  }
  PBL_LOG_DBG("Audio companion state %u -> %u", (unsigned)s_state, (unsigned)state);
  s_state = state;
  prv_update_ble_responsiveness_locked();
  prv_send_state_changed_locked();
}

static void prv_send_auth_result_locked(uint8_t token, uint8_t status, uint8_t granted) {
  uint8_t buf[sizeof(AudioCompanionAuthResultMsg)];
  const size_t len =
      audio_companion_protocol_build_auth_result(buf, sizeof(buf), token, status, granted);
  prv_notify_control_locked(buf, len);
}

static void prv_send_ack_locked(uint8_t token, uint8_t status) {
  uint8_t buf[sizeof(AudioCompanionAckMsg)];
  const size_t len = audio_companion_protocol_build_ack(buf, sizeof(buf), token, status);
  prv_notify_control_locked(buf, len);
}

static void prv_send_error_locked(uint8_t error_code, uint32_t detail) {
  uint8_t buf[sizeof(AudioCompanionErrorMsg)];
  const size_t len = audio_companion_protocol_build_error(buf, sizeof(buf), error_code, detail);
  prv_notify_control_locked(buf, len);
}

static void prv_send_revoked_locked(uint8_t reason) {
  uint8_t buf[sizeof(AudioCompanionRevokedMsg)];
  const size_t len = audio_companion_protocol_build_revoked(buf, sizeof(buf), reason);
  prv_notify_control_locked(buf, len);
}

// ---- Loss alert ----

static void prv_post_loss_alert(void) {
#ifndef UNITTEST
  AttributeList attr_list = {0};
  attribute_list_add_cstring(&attr_list, AttributeIdTitle, "Audio Companion");
  attribute_list_add_cstring(&attr_list, AttributeIdBody,
                             "Some audio could not be delivered to your audio app and was "
                             "skipped.");
  TimelineItem *item = timeline_item_create_with_attributes(
      pbl_realtime(), 0, TimelineItemTypeNotification, LayoutIdNotification, &attr_list, NULL);
  attribute_list_destroy_list(&attr_list);
  if (item) {
    item->header.from_watch = true;
    notifications_add_notification(item);
    timeline_item_destroy(item);
  }
#endif
  s_loss_alerts_posted++;
}

//! Tell the user why background audio turned itself off. Silence here would look like the setting
//! forgot itself, which is worse than the crash run it is reporting.
static void prv_post_stand_down_alert(void) {
#ifndef UNITTEST
  AttributeList attr_list = {0};
  attribute_list_add_cstring(&attr_list, AttributeIdTitle, "Audio Companion");
  attribute_list_add_cstring(&attr_list, AttributeIdBody,
                             "Background audio turned itself off after your watch restarted "
                             "several times. Settings shows what happened.");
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

static void prv_loss_alert_system_task_cb(void *data) {
  // Building a timeline notification allocates and touches the notification store; keep it off the
  // mic capture path (which runs under both s_lock and the mic driver's mutex on KernelBG).
  prv_post_loss_alert();
}

//! Decides (under s_lock) whether a "some audio was skipped" alert is due. Returns true if the
//! caller should post it from a plain system-task callback; the heavy notification work must not
//! run inline on the locked mic path.
static bool prv_maybe_alert_loss_locked(void) {
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  if (stats.dropped_overflow_frames < s_alert_baseline_dropped + LOSS_ALERT_THRESHOLD_FRAMES) {
    return false;
  }
  const uint32_t now_s = time_get_uptime_seconds();
  s_alert_baseline_dropped = stats.dropped_overflow_frames;
  if (s_last_alert_uptime_s != 0 &&
      (now_s - s_last_alert_uptime_s) < LOSS_ALERT_MIN_INTERVAL_SECONDS) {
    return false;
  }
  s_last_alert_uptime_s = now_s;
  PBL_LOG_WRN("Audio companion lost >%u frames; alerting user",
              (unsigned)LOSS_ALERT_THRESHOLD_FRAMES);
  return true;
}

// ---- Capture ----

static void prv_mic_data_handler(int16_t *samples, size_t sample_count, void *context);
static void prv_mic_preempted(void *context);
static void prv_begin_gap_pause_locked(uint8_t gap_reason);
static void prv_record_busy_gap_locked(bool last);

//! Record that capture should be running. The mic driver is only touched later, by
//! prv_apply_capture(), which the caller must invoke once it has dropped s_lock.
static void prv_start_capture_locked(void) {
  s_capture_wanted = true;
  s_owns_mic = true;
  s_capture_parked = false;
  // Whatever the mic-conflict backoff had reached, this is a fresh start: reset it so the next
  // failure retries promptly rather than inheriting a 30 s delay from an old episode.
  prv_stop_capture_retry_locked();
}

//! Record that capture should stop. Like prv_start_capture_locked(), the driver call happens in
//! prv_apply_capture().
static void prv_stop_capture_locked(void) {
  s_capture_wanted = false;
  s_owns_mic = false;
  // The trailing window and the high-pass memory describe audio that is about to stop arriving.
  // Carrying them across a pause would let a verdict be formed from two different rooms.
  prv_silence_detector_reset_locked();
}

//! Reconcile the mic driver with the intent recorded under s_lock.
//!
//! MUST be called with s_lock released: this is the function that actually takes the driver's
//! mutex, and taking it under s_lock is the lock-order inversion described above. s_capture_lock
//! serializes concurrent appliers and is itself never acquired while s_lock is held, so the
//! global order stays acyclic: s_capture_lock -> mic mutex -> s_lock.
//! Bookkeeping for a mic that stopped, released or taken. s_capture_lock held, s_lock not.
static void prv_note_mic_stopped(void) {
  s_mic_started = false;
  audio_companion_memory_trial_capture_stopped();
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_mic_on_since_ms != 0) {
    s_mic_on_ms_total += prv_uptime_ms() - s_mic_on_since_ms;
    s_mic_on_since_ms = 0;
  }
  pbl_mutex_unlock(&s_lock);
}

//! A question holds the mic: apps cannot take it from us then, as from any foreground owner.
//! s_capture_lock held, s_lock not.
static void prv_sync_mic_hold(void) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool hold = s_capture_wanted && prv_ptt_capturing_locked();
  pbl_mutex_unlock(&s_lock);
  if (hold != s_mic_held) {
    mic_manager_set_background_held(hold);
    s_mic_held = hold;
  }
#endif
}

//! The spool is in the external RAM and has only its reserve left there.
static bool prv_spool_at_reserve_locked(void) {
  AudioCompanionSpoolStats spool;
  audio_companion_spool_get_stats(&spool);
  const uint32_t reserve =
      PBL_MAX(spool.capacity_bytes / 100 * SPOOL_RESERVE_PERCENT, SPOOL_RESERVE_MIN_BYTES);
  return spool.external && spool.capacity_bytes - spool.current_bytes < reserve;
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
//! With the spool down to its reserve, the second is still recorded while more than this many
//! chunks have older audio of it to give up.
#define SECOND_MIC_SPARE_CHUNKS (2)

//! What recording both must leave the watch, looked at once a second. All of the kernel heap that
//! is free: with the microphone stopped, before both start (they take 35 KB, one takes 13); while
//! one records alone, before both are tried again; the least there may be before the second
//! encoder's 8 KB are given back; and when it may have them again, which the Round 2's smaller heap
//! has to be able to reach with one microphone's worth of it in use.
#define SECOND_MIC_CHECK_FRAMES       (50)
#define SECOND_MIC_START_FREE_BYTES   (52U * 1024U)
#define SECOND_MIC_RETRY_FREE_BYTES   (40U * 1024U)
#define SECOND_MIC_LOW_FREE_BYTES     (16U * 1024U)
#define SECOND_MIC_RECOVER_FREE_BYTES (26U * 1024U)
#define SECOND_MIC_RETRY_SECONDS      (10 * 60)
//! Where it is never quiet, or quiet is recorded too, the retry comes after this long all the same.
#define SECOND_MIC_RETRY_ANYWAY_SECONDS (30 * 60)

//! Both are recorded for a receiver that asks, once the spool is in the external RAM. On the heap
//! the second's frames would only be thrown away, and its 22 KB are what the first waits in there.
static bool prv_second_mic_wanted_locked(void) {
  return s_receiver_wants_second_mic && audio_companion_spool_uses_external_region();
}

//! Whether capture should be running on both microphones and is not, or the other way around. Only
//! what the receiver asks for and where the spool is change it; everything that comes and goes
//! leaves the second microphone's frames out instead (prv_second_mic_fits_locked), without a break
//! in the audio.
static bool prv_capture_wants_other_mics_locked(void) {
  return (prv_second_mic_wanted_locked() && !s_second_mic_failed) != (s_both_mics_buffer != NULL);
}

//! Starts capture on both microphones. False leaves nothing behind.
static bool prv_start_both_mics(size_t frame_samples) {
  const uint32_t free_bytes = audio_companion_spool_heap_free_bytes();
  if (free_bytes < SECOND_MIC_START_FREE_BYTES || !voice_speex_second_init()) {
    PBL_LOG_INFO("Audio companion: one microphone, %" PRIu32 " bytes free", free_bytes);
    return false;
  }
  s_second_encoder_ready = true;
  const size_t samples = frame_samples * MIC_MANAGER_DUAL_MIC_CHANNELS;
  s_both_mics_buffer = pbl_malloc(samples * sizeof(int16_t));
  if (s_both_mics_buffer != NULL &&
      mic_manager_acquire_channels(MicClientBackground, MIC_MANAGER_DUAL_MIC_CHANNELS,
                                   prv_mic_data_handler, NULL, s_both_mics_buffer, samples,
                                   prv_mic_preempted, NULL)) {
    return true;
  }
  prv_release_second_mic();
  return false;
}

//! A restart would cut into a question held to the watch.
static bool prv_restart_would_cut_question_locked(void) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  return prv_ptt_capturing_locked();
#else
  return false;
#endif
}

//! Gives the second encoder's memory back while the watch is short of it, and takes it again later.
//! The first microphone never stops for it. True when capture has to restart to change what it
//! records (prv_apply_capture()): the spool has moved, a question put a change off, or both are to
//! be tried again after they could not start, which waits for a quiet stretch, within reason, so
//! that no words are lost to it.
static bool prv_tend_second_mic_locked(void) {
  if (++s_second_mic_frames < SECOND_MIC_CHECK_FRAMES) {
    return false;
  }
  s_second_mic_frames = 0;
  if (prv_capture_wants_other_mics_locked()) {
    return !prv_restart_would_cut_question_locked();
  }
  if (!prv_second_mic_wanted_locked()) {
    return false;
  }
  const uint32_t free_bytes = audio_companion_spool_heap_free_bytes();
  if (s_both_mics_buffer == NULL) {
    const uint32_t waited_s = time_get_uptime_seconds() - s_second_mic_failed_at_s;
    if (waited_s <
            (s_silence_suppressing ? SECOND_MIC_RETRY_SECONDS : SECOND_MIC_RETRY_ANYWAY_SECONDS) ||
        prv_restart_would_cut_question_locked() || free_bytes < SECOND_MIC_RETRY_FREE_BYTES) {
      return false;
    }
    s_second_mic_failed = false;
    return true;
  }
  if (s_second_encoder_ready && free_bytes < SECOND_MIC_LOW_FREE_BYTES) {
    s_second_encoder_ready = false;
    voice_speex_second_deinit();
    PBL_LOG_INFO("Audio companion: second microphone off, %" PRIu32 " bytes free", free_bytes);
  } else if (!s_second_encoder_ready && free_bytes >= SECOND_MIC_RECOVER_FREE_BYTES) {
    s_second_encoder_ready = voice_speex_second_init();
  }
  return false;
}

//! Whether the next frame can carry the second microphone too. The first is the recording, so the
//! second goes in only where it cannot cost the first anything: with the spool in the external RAM,
//! where it can be taken out again for room, and the watch keeping up.
static bool prv_second_mic_fits_locked(void) {
  if (!s_second_encoder_ready || !s_receiver_wants_second_mic || mic_source_is_behind() ||
      mic_source_second_missing() || !audio_companion_spool_uses_external_region()) {
    return false;
  }
  return !prv_spool_at_reserve_locked() ||
         audio_companion_spool_second_chunks() > SECOND_MIC_SPARE_CHUNKS;
}
#else
static bool prv_capture_wants_other_mics_locked(void) {
  return false;
}

static bool prv_restart_would_cut_question_locked(void) {
  return false;
}
#endif

static void prv_apply_capture(void) {
  if (!s_initialized) {
    return;
  }
  pbl_mutex_lock(&s_capture_lock, PBL_FOREVER);
  // Before any start, so a question is never open to an app between acquiring and holding
  prv_sync_mic_hold();
  for (;;) {
    pbl_mutex_lock(&s_lock, PBL_FOREVER);
    const bool want = s_capture_wanted;
    // A question in progress puts it off: prv_tend_second_mic_locked() asks again after it
    const bool restart = want && s_mic_started && prv_capture_wants_other_mics_locked() &&
                         !prv_restart_would_cut_question_locked();
    pbl_mutex_unlock(&s_lock);

    if (restart) {
      mic_manager_release(MicClientBackground);
      prv_note_mic_stopped();
      // Only now: a frame still on its way would have been taken for the first after the break.
      // That one counts the break. A quiet stretch ends first, as before any pause.
      pbl_mutex_lock(&s_lock, PBL_FOREVER);
      prv_record_silence_gap_locked();
      prv_begin_gap_pause_locked(AudioCompanionGapReasonMicConflict);
      pbl_mutex_unlock(&s_lock);
      PBL_LOG_INFO("Audio companion: capture restarting for the second microphone");
    }

    if (want == s_mic_started) {
      if (!want) {
        // Stopped while another client had taken the mic: nothing left to write the frames.
        prv_release_speex_ref();
      }
      break;
    }

    if (!want) {
      mic_manager_release(MicClientBackground);
      // The mic is stopped, so no data handler writes into the encoder's frame buffer any more.
      prv_release_speex_ref();
      prv_note_mic_stopped();
      PBL_LOG_INFO("Audio companion: capture stopped");
      // The state change that stopped it has the receiver awake; its numbers can ride along.
      pbl_mutex_lock(&s_lock, PBL_FOREVER);
      prv_send_watch_stats_locked(AudioCompanionWatchStatsReasonCaptureStopped, false);
      pbl_mutex_unlock(&s_lock);
      continue; // intent may have flipped again while the driver call ran
    }

    bool started = false;
    prv_release_second_mic(); // left from a capture another client took the microphone from
    if (!s_holds_speex_ref) {
      s_holds_speex_ref = voice_speex_init();
    }
    if (s_holds_speex_ref) {
      int16_t *frame_buffer = voice_speex_get_frame_buffer();
      const size_t frame_samples = voice_speex_get_frame_size();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
      pbl_mutex_lock(&s_lock, PBL_FOREVER);
      const bool both = prv_second_mic_wanted_locked();
      pbl_mutex_unlock(&s_lock);
      if (both && frame_buffer && frame_samples > 0) {
        started = prv_start_both_mics(frame_samples);
      }
      s_second_mic_failed = both && !started;
      s_second_mic_failed_at_s = time_get_uptime_seconds();
#endif
      if (!started && frame_buffer && frame_samples > 0) {
        started = mic_manager_acquire(MicClientBackground, prv_mic_data_handler, NULL, frame_buffer,
                                      frame_samples, prv_mic_preempted, NULL);
      }
    } else {
      PBL_LOG_ERR("Audio companion: speex init failed");
    }
    s_mic_started = started;
    if (!started) {
      prv_release_speex_ref();
    }

    if (started) {
      pbl_mutex_lock(&s_lock, PBL_FOREVER);
      // Uptime is whole seconds here, so a run that starts inside the same second as it ends
      // would read as zero; nudge the origin so a stopped run always counts at least a moment.
      s_mic_on_since_ms = prv_uptime_ms() ? prv_uptime_ms() : 1;
      pbl_mutex_unlock(&s_lock);
      audio_companion_memory_trial_capture_started();
      PBL_LOG_INFO("Audio companion: capture started");
      continue;
    }

    // Mic owned by someone else (dictation, an app) or out of memory. Park on the conflict
    // state directly rather than re-running the state machine: prv_reevaluate_locked() would set
    // the intent straight back to "capture" and spin this loop on a start that cannot succeed.
    //
    // This used to claim "the next event to reach prv_reevaluate_locked() retries". In steady
    // state there is no such event. Re-evaluation happens on a subscription change, a disconnect,
    // AUTH/consent/enable, a mic-conflict hook, a runlevel change, a battery event that CROSSES a
    // threshold, or a checkpoint whose pause flag CHANGED -- and the phone's ordinary traffic
    // hits none of them: RECEIVER_HEALTH just ACKs, and an unchanged checkpoint returns early.
    // So a transient failure -- dictation holding the mic for a few seconds, or
    // voice_speex_init()'s pbl_malloc() losing a race under heap pressure -- became a
    // permanent PausedConflict. Note it does not even set s_mic_conflict_active, so it is a pure
    // latch with no tracked input that could clear it.
    //
    // So arm a retry. Backed off so a genuinely-held mic is not hammered, and cancelled the
    // moment capture starts.
    PBL_LOG_WRN("Audio companion: mic unavailable; treating as conflict");
    pbl_mutex_lock(&s_lock, PBL_FOREVER);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
    if (prv_ptt_capturing_locked()) {
      // A held question can't be heard: say so now rather than listen to nothing.
      prv_ptt_abandon_locked(AUDIO_COMPANION_ASSISTANT_ERROR_MIC_UNAVAILABLE);
    }
#endif
    s_capture_wanted = false;
    s_owns_mic = false;
    prv_stop_drain_timer_locked();
    prv_set_state_locked(AudioCompanionServiceStatePausedConflict);
    prv_arm_capture_retry_locked();
    pbl_mutex_unlock(&s_lock);
  }
  prv_sync_mic_hold();
  pbl_mutex_unlock(&s_capture_lock);
}

//! Data logging uploads are deliberately NOT held on while the microphone runs any more.
//! a2b3cd8cf did that so the hourly heartbeat would reach the official app through a night in
//! RunLevel_Stationary. The first night it ran (2026-09-10, 02:05-02:51), the watch dropped the
//! shared BLE link four times: a flush to an official app that was not answering walked PPoGATT
//! through its five resets to "Disconnecting because max resets reached", which takes the audio
//! companion's link down with it, and the phone was gone for ten minutes at a time -- 28 minutes
//! of genuine loss on a night the person had asked to be recorded. The Battery screen's telemetry
//! can wait for the next wrist movement; the recording cannot.

//! Flush everything the state machine deferred because it could not be done under s_lock.
//! MUST be called with s_lock released, and never from prv_mic_data_handler(): that runs with the
//! mic driver's mutex held, and prv_apply_capture() waits on that same mutex from other tasks.
static void prv_apply_pending(void) {
  prv_apply_capture();
  prv_apply_ble_responsiveness();
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
static void prv_retry_second_mic_system_task_cb(void *data) {
  prv_apply_pending();
}
#endif

//! Begin a pause that will become a STREAM_GAP when capture resumes.
static void prv_begin_gap_pause_locked(uint8_t gap_reason) {
  if (s_pending_resume_gap_reason == 0) {
    // Said now, or it would be placed where the recording resumes, which may be hours on.
    if (s_stream_active) {
      prv_record_busy_gap_locked(true);
    }
    s_pending_resume_gap_reason = gap_reason;
  }
}

//! Record the gap for an elapsed pause; consumes sequence numbers so gap ranges and subsequent
//! data stay self-consistent. Called with the first frame after the pause, which ended at
//! `frame_end_ticks`: the gap is all the time since the last frame before it, mic start-up
//! included, because the sample counter is the recording's clock.
static void prv_finish_gap_pause_locked(uint64_t frame_end_ticks) {
  if (s_pending_resume_gap_reason == 0 || !s_stream_active) {
    s_pending_resume_gap_reason = 0;
    return;
  }
  const uint64_t paused_ms = (frame_end_ticks - s_last_frame_end_ticks) * 1000 / PBL_TICK_HZ;
  const uint64_t gap_ms = (paused_ms > AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS)
                              ? paused_ms - AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS
                              : 0;
  uint64_t frames = (gap_ms + AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS / 2) /
                    AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS;
  if (frames > UINT32_MAX) {
    frames = UINT32_MAX;
  }
  uint32_t missing = (uint32_t)frames;
  if (missing == 0) {
    missing = 1;
  }
  audio_companion_spool_record_gap(s_next_sequence, missing, s_next_sample_index,
                                   s_pending_resume_gap_reason);
  s_next_sequence += missing;
  s_next_sample_index += (uint64_t)missing * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES;
  s_pending_resume_gap_reason = 0;
}

//! How often at most audio lost to a busy watch is reported. Every loss on its own would fill the
//! table of pending gaps, which then claims audio that is there.
#define BUSY_GAP_INTERVAL_S (30)

//! Records the audio lost to a busy watch before the frame that is about to be stored, or, when the
//! stream ends (@p last), all that is left to report.
static void prv_record_busy_gap_locked(bool last) {
  const uint32_t frames = s_busy_lost_samples / AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES;
  const uint32_t now_s = time_get_uptime_seconds();
  const bool wait = !last && s_busy_gap_at_s != 0 && now_s - s_busy_gap_at_s < BUSY_GAP_INTERVAL_S;
  if (frames == 0 || wait) {
    return;
  }
  audio_companion_spool_record_gap(s_next_sequence, frames, s_next_sample_index,
                                   AudioCompanionGapReasonWatchBusy);
  s_next_sequence += frames;
  s_next_sample_index += (uint64_t)frames * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES;
  s_busy_lost_samples -= frames * AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES;
  s_busy_gap_at_s = now_s ? now_s : 1; // never 0 once reported
}

static void prv_park_capture_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_owns_mic && !prv_session_ready_locked()) {
    PBL_LOG_DBG("Audio companion: receiver away and no room or time left; parking capture");
    // Close any suppression run first, exactly as every other pause path does. Leaving one open
    // would let the TransportReset pause below consume the sequence range the silence gap still
    // claims, and the receiver would be told two different stories about the same frames.
    prv_record_silence_gap_locked();
    prv_stop_capture_locked();
    s_capture_parked = true;
    prv_begin_gap_pause_locked(AudioCompanionGapReasonTransportReset);
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

//! Offline bookkeeping for one captured frame; true when capture should park.
//!
//! Shared by the encoded and the suppressed paths. It used to run only on the encoded path, which
//! was harmless while the detector could never fire and is not any more: suppression stops the
//! encoder and the radio but NOT the PDM rails, buffers and clocks, which the Session 17 battery
//! audit found to be the dominant cost. A quiet room plus a receiver that is never coming back
//! would otherwise hold the microphone open indefinitely -- precisely the outcome this park was
//! written to prevent.
static bool prv_note_offline_frame_locked(void) {
  if (prv_session_ready_locked()) {
    return false;
  }
  // Offline: keep the most RECENT audio, and only give up after a long absence.
  //
  // This used to park the microphone on the very first overflowed frame, which threw away the
  // whole point of a drop-oldest ring. The spool recycles its oldest chunk quite happily, so once
  // it is full it holds a rolling window of the last ~4-67 seconds (the range is wide because the
  // ring only grows past CONFIG_AUDIO_COMPANION_SPOOL_MIN_BYTES while kernel heap headroom
  // allows). Parking at the first drop meant an outage a second longer than that window cost
  // EVERYTHING after it, not just the overflow -- and nothing un-parks capture except a receiver
  // reattaching, so a phone that was suspended for two minutes came back to a watch that had
  // stopped listening. Cycling instead means the user keeps the most recent window, which is what
  // a person expects from a background recorder, and the overflow is already reported honestly as
  // a SpoolOverflow gap.
  //
  // The park still exists, because a microphone running for a receiver that is never coming back
  // is a real battery cost. It is on a TIMER rather than on the first dropped frame:
  // OFFLINE_CAPTURE_PARK_MS of continuous absence, which is far longer than any suspension,
  // jettison or Bluetooth relaunch and short enough to matter overnight. In the external RAM,
  // which holds over an hour, it is the first microphone's audio reaching the reserve.
  if (s_offline_since_ms == 0) {
    s_offline_since_ms = prv_uptime_ms();
  }
  if (audio_companion_spool_uses_external_region()) {
    return prv_spool_at_reserve_locked() && audio_companion_spool_second_chunks() == 0;
  }
  return (prv_uptime_ms() - s_offline_since_ms) >= OFFLINE_CAPTURE_PARK_MS;
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
// ---- Push-to-talk (PROTOCOL.md 4.4) ----
//
// A question is captured by the same mic and encoder as the recording, but leaves on its own
// path: queued here (never in the spool), never silence-skipped, sent as it is encoded. The mic
// handler and the state machine only record what to do under s_lock; notifications go out from
// the system task (prv_ptt_send_system_task_cb), like the drain.

static void prv_ptt_send_system_task_cb(void *data);

static bool prv_ptt_capturing_locked(void) {
  return s_ptt.phase != PttPhaseIdle;
}

static bool prv_ptt_sending_locked(void) {
  return s_ptt.start_pending || s_ptt.finish_pending || s_ptt.pick_pending ||
         s_ptt_queue_frames > 0;
}

static bool prv_ptt_receiver_ready_locked(void) {
  return prv_session_ready_locked() && s_session.control_subscribed;
}

static void prv_ptt_queue_reset_locked(void) {
  s_ptt_queue_head = 0;
  s_ptt_queue_used = 0;
  s_ptt_queue_frames = 0;
}

static void prv_ptt_queue_copy_in(uint16_t at, const uint8_t *data, uint16_t length) {
  for (uint16_t i = 0; i < length; i++) {
    s_ptt_queue[(at + i) % PTT_QUEUE_BYTES] = data[i];
  }
}

static void prv_ptt_queue_copy_out(uint16_t at, uint8_t *out, uint16_t length) {
  for (uint16_t i = 0; i < length; i++) {
    out[i] = s_ptt_queue[(at + i) % PTT_QUEUE_BYTES];
  }
}

static uint16_t prv_ptt_queue_frame_length(uint16_t at) {
  uint8_t header[2];
  prv_ptt_queue_copy_out(at, header, sizeof(header));
  return (uint16_t)(header[0] | (header[1] << 8));
}

static void prv_ptt_queue_pop_locked(void) {
  const uint16_t total = 2 + prv_ptt_queue_frame_length(s_ptt_queue_head);
  s_ptt_queue_head = (s_ptt_queue_head + total) % PTT_QUEUE_BYTES;
  s_ptt_queue_used -= total;
  s_ptt_queue_frames--;
}

//! Queues one encoded frame; the oldest go first when the queue is full (the receiver sees the
//! missing frame numbers as lost audio).
static void prv_ptt_queue_push_locked(const uint8_t *encoded, uint16_t length) {
  if (2 + length > PTT_QUEUE_BYTES) {
    return;
  }
  while (s_ptt_queue_used + 2 + length > PTT_QUEUE_BYTES && s_ptt_queue_frames > 0) {
    prv_ptt_queue_pop_locked();
  }
  const uint8_t header[2] = {(uint8_t)(length & 0xFF), (uint8_t)(length >> 8)};
  const uint16_t at = (s_ptt_queue_head + s_ptt_queue_used) % PTT_QUEUE_BYTES;
  prv_ptt_queue_copy_in(at, header, sizeof(header));
  prv_ptt_queue_copy_in((at + 2) % PTT_QUEUE_BYTES, encoded, length);
  s_ptt_queue_used += 2 + length;
  s_ptt_queue_frames++;
}

static void prv_ptt_post_send_locked(void) {
  if (s_ptt.send_posted) {
    return;
  }
  s_ptt.send_posted = true;
  pbl_sys_work_call(prv_ptt_send_system_task_cb, NULL);
}

//! NewTimers task: must never block on s_lock, so it only queues the send.
static void prv_ptt_retry_timer_cb(struct pbl_work *work) {
  prv_ptt_send_system_task_cb(NULL);
}

static void prv_ptt_arm_retry_locked(void) {
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_ptt_retry_timer, PBL_MSEC(PTT_RETRY_MS));
}

static void prv_ptt_set_fast_link_locked(bool on) {
  if (s_ptt.fast_link == on) {
    return;
  }
  s_ptt.fast_link = on;
  prv_update_ble_responsiveness_locked();
}

static void prv_ptt_fast_link_timer_cb(struct pbl_work *work);
static void prv_assistant_maybe_notify_locked(void);

//! PTT_QUIET_LIMIT_MS passed with no word from the receiver about the question on screen: the link
//! goes back to its idle pace, and the question waits on, up to PTT_ANSWER_LIMIT_MS.
static void prv_ptt_fast_link_expired_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  prv_ptt_set_fast_link_locked(false);
  const bool waiting = s_assistant.phase == AudioCompanionAssistantPhaseSending ||
                       s_assistant.phase == AudioCompanionAssistantPhaseWaiting ||
                       s_assistant.phase == AudioCompanionAssistantPhaseAnswering;
  if (!s_ptt_quiet_backstop && waiting) {
    s_ptt_quiet_backstop = true;
    pbl_delayed_work_reschedule(&pbl_sys_workq, &s_ptt_fast_link_timer,
                                PBL_MSEC(PTT_ANSWER_LIMIT_MS - PTT_QUIET_LIMIT_MS));
    pbl_mutex_unlock(&s_lock);
    prv_apply_pending();
    return;
  }
  s_ptt_quiet_backstop = false;
  if (!prv_ptt_capturing_locked() && !prv_ptt_sending_locked()) {
    prv_assistant_drop_before_locked();
    switch (s_assistant.phase) {
      case AudioCompanionAssistantPhaseSending:
      case AudioCompanionAssistantPhaseWaiting:
        assistant_view_set_error(&s_assistant, AudioCompanionAssistantErrorNoAnswer);
        break;
      case AudioCompanionAssistantPhaseAnswering:
        // Part of an answer and then silence: show what came as the whole of it.
        assistant_view_set_phase(&s_assistant, AudioCompanionAssistantPhaseDone);
        break;
      default:
        break;
    }
    prv_assistant_maybe_notify_locked();
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

static void prv_ptt_fast_link_timer_cb(struct pbl_work *work) {
  prv_ptt_fast_link_expired_system_task_cb(NULL);
}

static void prv_ptt_start_fast_link_locked(void) {
  prv_ptt_set_fast_link_locked(true);
  s_ptt_quiet_backstop = false;
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_ptt_fast_link_timer, PBL_MSEC(PTT_QUIET_LIMIT_MS));
}

static void prv_ptt_apply_system_task_cb(void *data) {
  prv_apply_pending();
}

//! Whether `view` is an exchange of the conversation worth coming back to: something was said.
static bool prv_assistant_is_exchange(const AudioCompanionAssistantView *view) {
  switch (view->phase) {
    case AudioCompanionAssistantPhaseWaiting:
    case AudioCompanionAssistantPhaseAnswering:
    case AudioCompanionAssistantPhaseDone:
      return true;
    case AudioCompanionAssistantPhaseError:
      return view->error == AudioCompanionAssistantErrorStillWorking;
    default:
      return false;
  }
}

static void prv_assistant_drop_before_locked(void) {
  pbl_free(s_assistant_before);
  s_assistant_before = NULL;
}

//! s_lock held. A question begins on the view: keep the exchange it replaces, if there is one
//! and the heap can spare it.
static void prv_assistant_keep_before_locked(void) {
  if (!prv_assistant_is_exchange(&s_assistant)) {
    prv_assistant_drop_before_locked();
    return;
  }
  if (!s_assistant_before) {
    s_assistant_before = pbl_malloc(sizeof(*s_assistant_before));
  }
  if (s_assistant_before) {
    *s_assistant_before = s_assistant;
  }
}

//! s_lock held. The question on the view came to nothing: the exchange before it is shown again,
//! with `notice` (0, or why). False when there was none to give back.
static bool prv_assistant_restore_before_locked(uint8_t notice) {
  if (!s_assistant_before) {
    return false;
  }
  const uint32_t generation = s_assistant.generation;
  s_assistant = *s_assistant_before;
  s_assistant.generation = generation + 1;
  s_assistant.notice = notice;
  prv_assistant_drop_before_locked();
  return true;
}

//! The question's capture is over: END or CANCEL goes out after whatever audio is queued (or,
//! for a cancel, instead of it). Stops the mic unless recording wants it.
static void prv_ptt_finish_locked(uint8_t event, uint8_t detail) {
  const bool cancel = event == AudioCompanionPttEventCancel;
  s_ptt.phase = PttPhaseIdle;
  if (cancel) {
    prv_ptt_queue_reset_locked();
  }
  if (cancel && s_ptt.start_pending) {
    // The receiver never heard of this question: say nothing at all.
    s_ptt.start_pending = false;
  } else {
    s_ptt.finish_pending = true;
    s_ptt.finish_event = event;
    s_ptt.finish_detail = detail;
    s_ptt.finish_frames = s_ptt.frames;
  }
  if (s_assistant.turn == s_ptt.turn) {
    if (cancel) {
      // Never asked: the conversation is as it was before the hold.
      if (!prv_assistant_restore_before_locked(0)) {
        assistant_view_set_phase(&s_assistant, AudioCompanionAssistantPhaseIdle);
      }
      prv_ptt_set_fast_link_locked(false);
    } else {
      assistant_view_set_phase(&s_assistant, AudioCompanionAssistantPhaseSending);
    }
  }
  prv_reevaluate_locked();
  prv_ptt_post_send_locked();
}

//! Nothing more can go out for this question (the receiver left): drop it and say so.
static void prv_ptt_abandon_locked(uint8_t error) {
  const bool shown = s_assistant.turn == s_ptt.turn &&
                     s_assistant.phase != AudioCompanionAssistantPhaseIdle &&
                     s_assistant.phase != AudioCompanionAssistantPhaseDone &&
                     s_assistant.phase != AudioCompanionAssistantPhaseError;
  const bool was_capturing = prv_ptt_capturing_locked();
  const bool pick_shown = s_ptt.pick_pending && s_assistant.turn == s_ptt.pick_turn &&
                          s_assistant.phase == AudioCompanionAssistantPhaseWaiting;
  s_ptt.phase = PttPhaseIdle;
  s_ptt.start_pending = false;
  s_ptt.finish_pending = false;
  s_ptt.pick_pending = false;
  if (pick_shown) {
    assistant_view_set_error(&s_assistant, error);
  }
  prv_ptt_queue_reset_locked();
  if (shown && error) {
    assistant_view_set_error(&s_assistant, error);
    prv_assistant_drop_before_locked();
  }
  prv_ptt_set_fast_link_locked(false);
  if (was_capturing) {
    prv_reevaluate_locked();
  }
}

//! One PTT_AUDIO notification with as many queued frames as fit. False on backpressure.
static bool prv_ptt_send_audio_batch_locked(void) {
  const uint16_t mtu = pbl_bt_audio_companion_get_effective_mtu();
  uint8_t message[256];
  const size_t budget =
      (mtu > 3 && (size_t)mtu - 3 < sizeof(message)) ? (size_t)mtu - 3 : sizeof(message);
  const size_t header = sizeof(AudioCompanionPttAudioHeader);
  size_t offset = header;
  uint8_t count = 0;
  uint16_t at = s_ptt_queue_head;
  while (count < s_ptt_queue_frames && count < AUDIO_COMPANION_MAX_FRAMES_PER_DATA_MSG) {
    const uint16_t length = prv_ptt_queue_frame_length(at);
    if (offset + 2 + length > budget) {
      break;
    }
    prv_ptt_queue_copy_out(at, message + offset, (uint16_t)(2 + length));
    offset += 2 + length;
    at = (at + 2 + length) % PTT_QUEUE_BYTES;
    count++;
  }
  if (count == 0) {
    // A frame that can't fit this link's MTU can never go; drop it rather than stall the turn.
    prv_ptt_queue_pop_locked();
    return true;
  }
  const uint16_t first_frame = (uint16_t)(s_ptt.frames - s_ptt_queue_frames);
  audio_companion_protocol_build_ptt_audio_header(message, header, s_ptt.turn, first_frame, count);
  if (!pbl_bt_audio_companion_notify_data(message, offset)) {
    s_send_backpressure_events++;
    return false;
  }
  for (uint8_t i = 0; i < count; i++) {
    prv_ptt_queue_pop_locked();
  }
  return true;
}

static void prv_ptt_send_locked(void) {
  if (!prv_ptt_sending_locked() || s_ptt.phase == PttPhaseArmed) {
    return;
  }
  if (!prv_ptt_receiver_ready_locked()) {
    prv_ptt_abandon_locked(AUDIO_COMPANION_ASSISTANT_ERROR_PHONE_UNAVAILABLE);
    return;
  }
  uint8_t event[sizeof(AudioCompanionPttEventMsg)];
  if (s_ptt.start_pending) {
    const size_t length = audio_companion_protocol_build_ptt_event(
        event, sizeof(event), s_ptt.turn, AudioCompanionPttEventStart, s_ptt.trigger, 0,
        AUDIO_COMPANION_PTT_MAX_SECONDS);
    if (!pbl_bt_audio_companion_notify_control(event, length)) {
      prv_ptt_arm_retry_locked();
      return;
    }
    s_ptt.start_pending = false;
  }
  while (s_ptt_queue_frames > 0) {
    if (!prv_ptt_send_audio_batch_locked()) {
      prv_ptt_arm_retry_locked();
      return;
    }
  }
  if (s_ptt.finish_pending) {
    const size_t length = audio_companion_protocol_build_ptt_event(
        event, sizeof(event), s_ptt.turn, s_ptt.finish_event, s_ptt.finish_detail,
        s_ptt.finish_frames, 0);
    if (!pbl_bt_audio_companion_notify_control(event, length)) {
      prv_ptt_arm_retry_locked();
      return;
    }
    s_ptt.finish_pending = false;
    PBL_LOG_INFO("Push-to-talk %u: %s, %u frames", s_ptt.turn,
                 s_ptt.finish_event == AudioCompanionPttEventEnd ? "sent" : "cancelled",
                 s_ptt.finish_frames);
    if (s_ptt.finish_event == AudioCompanionPttEventEnd && s_assistant.turn == s_ptt.turn &&
        s_assistant.phase == AudioCompanionAssistantPhaseSending) {
      assistant_view_set_phase(&s_assistant, AudioCompanionAssistantPhaseWaiting);
    }
  }
  if (s_ptt.pick_pending) {
    const size_t length = audio_companion_protocol_build_ptt_event(
        event, sizeof(event), s_ptt.pick_turn, AudioCompanionPttEventPick, s_ptt.pick_index, 0, 0);
    if (!pbl_bt_audio_companion_notify_control(event, length)) {
      prv_ptt_arm_retry_locked();
      return;
    }
    s_ptt.pick_pending = false;
    PBL_LOG_INFO("Push-to-talk %u: option %u picked", s_ptt.pick_turn, s_ptt.pick_index + 1);
  }
}

static void prv_ptt_send_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_ptt.send_posted = false;
  prv_ptt_send_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

//! One encoded frame from the mic handler (mic driver mutex and s_lock held). True when a send
//! should be posted; never touches the driver.
static bool prv_ptt_capture_frame_locked(const uint8_t *encoded, uint16_t length) {
  if (!prv_ptt_capturing_locked()) {
    return false;
  }
  s_ptt.frames++;
  prv_ptt_queue_push_locked(encoded, length);
  switch (s_ptt.phase) {
    case PttPhaseArmed:
      if (s_ptt.frames > PTT_PRE_ROLL_MAX_FRAMES) {
        // Armed for 1.5 s and never confirmed: the hold went somewhere else.
        s_ptt.phase = PttPhaseIdle;
        prv_ptt_queue_reset_locked();
        prv_reevaluate_locked();
        pbl_sys_work_call(prv_ptt_apply_system_task_cb, NULL);
      }
      return false;
    case PttPhaseLive: {
      const uint16_t recorded_ds =
          (uint16_t)(s_ptt.frames * AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS / 100);
      if (s_assistant.turn == s_ptt.turn && recorded_ds != s_assistant.recorded_ds) {
        s_assistant.recorded_ds = recorded_ds;
        s_assistant.generation++;
      }
      if (s_ptt.frames >= PTT_MAX_FRAMES) {
        if (s_assistant.turn == s_ptt.turn) {
          s_assistant.reached_max = true;
        }
        prv_ptt_finish_locked(AudioCompanionPttEventEnd, AudioCompanionPttEndMaxLength);
      }
      return true;
    }
    case PttPhaseEnding:
      if (s_ptt.frames >= s_ptt.end_frame) {
        prv_ptt_finish_locked(AudioCompanionPttEventEnd, AudioCompanionPttEndReleased);
      }
      return true;
    case PttPhaseIdle:
      break;
  }
  return false;
}

//! The receiver is gone (disconnect, revoke, forget): any question in flight is over.
static void prv_ptt_receiver_gone_locked(void) {
  if (prv_ptt_capturing_locked() || prv_ptt_sending_locked() || s_ptt.fast_link) {
    prv_ptt_abandon_locked(AUDIO_COMPANION_ASSISTANT_ERROR_PHONE_UNAVAILABLE);
  } else if (s_assistant.phase == AudioCompanionAssistantPhaseWaiting ||
             s_assistant.phase == AudioCompanionAssistantPhaseAnswering) {
    assistant_view_set_error(&s_assistant, AUDIO_COMPANION_ASSISTANT_ERROR_PHONE_UNAVAILABLE);
  }
  prv_assistant_drop_before_locked();
}

//! The runlevels a question can't override: panic/reset, firmware update, critical battery. A
//! low battery or a still wrist only pauses the recording, never a held button.
static bool prv_ptt_runlevel_allows_locked(void) {
  switch (s_runlevel) {
    case RunLevel_BareMinimum:
    case RunLevel_FirmwareUpdate:
    case RunLevel_LowPower:
      return false;
    default:
      return true;
  }
}

//! s_lock held. Why a question can't start now, or 0 when it can.
static uint8_t prv_ptt_unavailable_error_locked(void) {
  if (prv_ptt_capturing_locked() || prv_ptt_sending_locked()) {
    return AudioCompanionAssistantErrorBusy;
  }
  if (!prv_ptt_receiver_ready_locked()) {
    return AUDIO_COMPANION_ASSISTANT_ERROR_PHONE_UNAVAILABLE;
  }
  if (s_mic_conflict_active || s_error || !prv_ptt_runlevel_allows_locked()) {
    return AUDIO_COMPANION_ASSISTANT_ERROR_MIC_UNAVAILABLE;
  }
  return 0;
}

//! s_lock held. Starts a question's capture; false when it can't.
static bool prv_ptt_arm_locked(ButtonId button, uint8_t trigger) {
  if (prv_ptt_unavailable_error_locked()) {
    return false;
  }
  s_ptt_turn_counter = (uint8_t)(s_ptt_turn_counter + 1);
  if (s_ptt_turn_counter == 0) {
    s_ptt_turn_counter = 1;
  }
  const bool fast_link = s_ptt.fast_link;
  s_ptt = (PttState){
    .phase = PttPhaseArmed,
    .turn = s_ptt_turn_counter,
    .trigger = trigger,
    .button = button,
    .fast_link = fast_link,
  };
  prv_ptt_queue_reset_locked();
  prv_reevaluate_locked();
  return true;
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_UI_SHELL
static bool s_shell_view;

void audio_companion_assistant_shell_view(const AudioCompanionAssistantView *view) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const uint32_t generation = s_assistant.generation + 1;
  s_shell_view = view != NULL;
  if (view) {
    s_assistant = *view;
  } else {
    assistant_view_clear(&s_assistant);
  }
  s_assistant.generation = generation;
  pbl_mutex_unlock(&s_lock);
}
#endif

bool audio_companion_ptt_available(void) {
  if (!s_initialized) {
    return false;
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_UI_SHELL
  if (s_shell_view) {
    return true;
  }
#endif
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const uint8_t error = prv_ptt_unavailable_error_locked();
  pbl_mutex_unlock(&s_lock);
  return error == 0 || error == AudioCompanionAssistantErrorBusy;
}

bool audio_companion_ptt_arm(ButtonId button, AudioCompanionPttTrigger trigger) {
  if (!s_initialized) {
    return false;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool armed = prv_ptt_arm_locked(button, trigger);
  pbl_mutex_unlock(&s_lock);
  if (armed) {
    PBL_LOG_DBG("Push-to-talk armed (button %u)", button);
    prv_apply_pending();
  }
  return armed;
}

void audio_companion_ptt_commit(void) {
  if (!s_initialized) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_ptt.phase == PttPhaseIdle) {
    // The press found nothing to listen with (no phone, mic busy): say why on the screen that is
    // about to open. A question still going out keeps the screen it has.
    const uint8_t error = prv_ptt_unavailable_error_locked();
    if (error && error != AudioCompanionAssistantErrorBusy) {
      s_ptt_turn_counter =
          (uint8_t)(s_ptt_turn_counter + 1) ? (uint8_t)(s_ptt_turn_counter + 1) : 1;
      assistant_view_begin(&s_assistant, s_ptt_turn_counter, AUDIO_COMPANION_PTT_MAX_SECONDS);
      assistant_view_set_error(&s_assistant, error);
    }
    pbl_mutex_unlock(&s_lock);
    return;
  }
  if (s_ptt.phase != PttPhaseArmed) {
    pbl_mutex_unlock(&s_lock);
    return;
  }
  s_ptt.phase = PttPhaseLive;
  s_ptt.commit_frame = s_ptt.frames;
  s_ptt.start_pending = true;
  prv_assistant_keep_before_locked();
  assistant_view_begin(&s_assistant, s_ptt.turn, AUDIO_COMPANION_PTT_MAX_SECONDS);
  s_assistant.began_at = pbl_realtime();
  prv_ptt_start_fast_link_locked();
  prv_ptt_post_send_locked();
  PBL_LOG_INFO("Push-to-talk %u: listening", s_ptt.turn);
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

void audio_companion_ptt_cancel(void) {
  if (!s_initialized) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_ptt.phase == PttPhaseArmed) {
    s_ptt.phase = PttPhaseIdle;
    prv_ptt_queue_reset_locked();
    prv_reevaluate_locked();
  } else if (s_ptt.phase == PttPhaseLive || s_ptt.phase == PttPhaseEnding) {
    prv_ptt_finish_locked(AudioCompanionPttEventCancel, AudioCompanionPttCancelCancelled);
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

void audio_companion_ptt_handle_button(ButtonId button, bool pressed) {
  if (!s_initialized || pressed) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (button != s_ptt.button) {
    pbl_mutex_unlock(&s_lock);
    return;
  }
  bool apply = false;
  if (s_ptt.phase == PttPhaseArmed) {
    // Released before the hold was confirmed: a short press. Nothing was sent; drop the audio.
    s_ptt.phase = PttPhaseIdle;
    prv_ptt_queue_reset_locked();
    prv_reevaluate_locked();
    apply = true;
  } else if (s_ptt.phase == PttPhaseLive) {
    if ((uint16_t)(s_ptt.frames - s_ptt.commit_frame) < PTT_TOO_SHORT_FRAMES) {
      prv_ptt_finish_locked(AudioCompanionPttEventCancel, AudioCompanionPttCancelTooShort);
    } else {
      s_ptt.phase = PttPhaseEnding;
      s_ptt.end_frame = (uint16_t)(s_ptt.frames + PTT_TAIL_FRAMES);
      if (s_assistant.turn == s_ptt.turn) {
        assistant_view_set_phase(&s_assistant, AudioCompanionAssistantPhaseSending);
      }
    }
    apply = true;
  }
  pbl_mutex_unlock(&s_lock);
  if (apply) {
    prv_apply_pending();
  }
}

uint32_t audio_companion_assistant_get_view(AudioCompanionAssistantView *out) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (out) {
    *out = s_assistant;
  }
  const uint32_t generation = s_assistant.generation;
  pbl_mutex_unlock(&s_lock);
  return generation;
}

bool audio_companion_assistant_get_before(AudioCompanionAssistantView *out) {
  if (!s_initialized || !out) {
    return false;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool have = s_assistant_before != NULL;
  if (have) {
    *out = *s_assistant_before;
  }
  pbl_mutex_unlock(&s_lock);
  return have;
}

// ---- The conversation, on screen and off ----

static void prv_assistant_post_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  // Built under the lock from what is on the view now: the screen may have opened, or another
  // exchange begun, since this was asked for.
  void *built = NULL;
  if (s_assistant_notifier && !s_assistant_screen_open &&
      s_assistant.turn == (uint8_t)(uintptr_t)data &&
      assistant_view_wants_notification(&s_assistant)) {
    built = s_assistant_notifier->build(&s_assistant);
  }
  const AudioCompanionAssistantNotifier *notifier = s_assistant_notifier;
  pbl_mutex_unlock(&s_lock);
  if (!built) {
    return;
  }
  Uuid id;
  notifier->post(built, &id);
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool opened_meanwhile = s_assistant_screen_open;
  if (!opened_meanwhile) {
    if (s_assistant_notified_count == ASSISTANT_MAX_NOTIFIED) {
      memmove(&s_assistant_notified[0], &s_assistant_notified[1],
              sizeof(s_assistant_notified[0]) * (ASSISTANT_MAX_NOTIFIED - 1));
      s_assistant_notified_count--;
    }
    s_assistant_notified[s_assistant_notified_count++] = (AudioCompanionAssistantMissed){
      .id = id,
      .turn = (uint8_t)(uintptr_t)data,
    };
  }
  pbl_mutex_unlock(&s_lock);
  if (opened_meanwhile) {
    notifier->remove(&id);
  }
}

//! s_lock held. What the view now shows ended while its screen was closed: say it in a
//! notification, from the system task.
static void prv_assistant_maybe_notify_locked(void) {
  if (s_assistant_screen_open || !s_assistant_notifier ||
      !assistant_view_wants_notification(&s_assistant)) {
    return;
  }
  pbl_sys_work_call(prv_assistant_post_system_task_cb, (void *)(uintptr_t)s_assistant.turn);
}

typedef struct {
  uint8_t count;
  Uuid ids[ASSISTANT_MAX_NOTIFIED];
} AssistantNotifiedIds;

static void prv_assistant_remove_system_task_cb(void *data) {
  AssistantNotifiedIds *taken = data;
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const AudioCompanionAssistantNotifier *notifier = s_assistant_notifier;
  pbl_mutex_unlock(&s_lock);
  for (uint8_t i = 0; notifier && i < taken->count; i++) {
    notifier->remove(&taken->ids[i]);
  }
  pbl_free(taken);
}

void audio_companion_assistant_take_back(const AudioCompanionAssistantMissed *missed,
                                         uint8_t count) {
  if (!s_initialized || !missed || count == 0) {
    return;
  }
  AssistantNotifiedIds *taken = pbl_malloc(sizeof(*taken));
  if (!taken) {
    return;
  }
  taken->count = PBL_MIN(count, ASSISTANT_MAX_NOTIFIED);
  for (uint8_t i = 0; i < taken->count; i++) {
    taken->ids[i] = missed[i].id;
  }
  pbl_sys_work_call(prv_assistant_remove_system_task_cb, taken);
}

void audio_companion_assistant_set_notifier(const AudioCompanionAssistantNotifier *notifier) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_assistant_notifier = notifier;
  pbl_mutex_unlock(&s_lock);
}

uint8_t audio_companion_assistant_screen_opened(AudioCompanionAssistantMissed *missed,
                                                uint8_t max) {
  if (!s_initialized) {
    return 0;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_assistant_screen_open = true;
  // The screen shows them as part of the conversation, then takes them back.
  const uint8_t count = missed ? PBL_MIN(max, s_assistant_notified_count) : 0;
  const uint8_t skip = s_assistant_notified_count - count;
  if (count) {
    memcpy(missed, &s_assistant_notified[skip], sizeof(s_assistant_notified[0]) * count);
  }
  s_assistant_notified_count = 0;
  pbl_mutex_unlock(&s_lock);
  return count;
}

void audio_companion_assistant_screen_closed(void) {
  if (!s_initialized) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_assistant_screen_open = false;
  if (s_ptt.phase == PttPhaseArmed) {
    // A press that never became a question: nothing was sent.
    s_ptt.phase = PttPhaseIdle;
    prv_ptt_queue_reset_locked();
    prv_reevaluate_locked();
  } else if (s_ptt.phase == PttPhaseLive) {
    // Left while still holding the button: the question is abandoned.
    prv_ptt_finish_locked(AudioCompanionPttEventCancel, AudioCompanionPttCancelCancelled);
  }
  // A question already released keeps going; its answer comes as a notification. A failure was
  // read, and the next visit starts without it.
  if (s_assistant.phase == AudioCompanionAssistantPhaseError && !prv_ptt_capturing_locked() &&
      !prv_ptt_sending_locked()) {
    assistant_view_clear(&s_assistant);
  } else if (s_assistant.notice) {
    s_assistant.notice = 0;
    s_assistant.generation++;
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

bool audio_companion_assistant_pick(uint8_t turn, uint8_t index) {
  if (!s_initialized) {
    return false;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool shown = turn != 0 && s_assistant.turn == turn &&
                     s_assistant.phase == AudioCompanionAssistantPhaseDone &&
                     index < s_assistant.option_count && s_assistant.options[index][0];
  const bool ready =
      prv_ptt_receiver_ready_locked() && !s_ptt.pick_pending && !prv_ptt_capturing_locked();
  if (shown && ready) {
    s_ptt.pick_pending = true;
    s_ptt.pick_turn = turn;
    s_ptt.pick_index = index;
    assistant_view_pick(&s_assistant, index);
    prv_ptt_start_fast_link_locked();
    prv_ptt_post_send_locked();
  }
  pbl_mutex_unlock(&s_lock);
  if (shown && ready) {
    prv_apply_pending();
  }
  return shown && ready;
}

bool audio_companion_send_watch_action_result(uint8_t action_id, uint8_t status, uint8_t value,
                                              const char *text) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  uint8_t buf[sizeof(AudioCompanionWatchActionResultMsg) + 1 +
              AUDIO_COMPANION_WATCH_ACTION_RESULT_TEXT_MAX_BYTES];
  const size_t length = audio_companion_protocol_build_watch_action_result(
      buf, sizeof(buf), action_id, status, value, text);
  const bool sent = s_session.authorized && s_session.control_subscribed &&
                    pbl_bt_audio_companion_notify_control(buf, length);
  pbl_mutex_unlock(&s_lock);
  return sent;
}
#endif // CONFIG_SERVICE_AUDIO_COMPANION_PTT

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
// All updates run under s_lock. Never format or write logs on these paths.
static struct audio_companion_work s_work;

void audio_companion_take_work(struct audio_companion_work *out) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  *out = s_work;
  s_work = (struct audio_companion_work){0};
  out->pending = audio_companion_spool_frames_pending_send();
  out->mode = s_silence_mode;
  out->external = audio_companion_spool_uses_external_region();
  pbl_mutex_unlock(&s_lock);
}

static void prv_note_encode(uint32_t start, uint64_t *total, uint32_t *calls) {
  const uint32_t cycles = pbl_cycle_get_32() - start;
  *total += cycles;
  ++*calls;
  if (cycles > s_work.max_encode_cycles) {
    s_work.max_encode_cycles = cycles;
  }
}
#endif

static void prv_mic_data_handler(int16_t *samples, size_t sample_count, void *context) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  // Two consumers share the mic: the recording (only while it wants capture and a stream is
  // open) and a held push-to-talk button. A frame goes only to the ones that want it, so with
  // recording paused or off a question never lands in the recording.
  const bool recording = s_owns_mic && s_record_capture && s_stream_active;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  const bool ptt = s_owns_mic && prv_ptt_capturing_locked();
#else
  const bool ptt = false;
#endif
  if (!recording && !ptt) {
    pbl_mutex_unlock(&s_lock);
    return;
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  const uint32_t prepare = pbl_cycle_get_32();
#endif
  const size_t expected_samples = (size_t)voice_speex_get_frame_size();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
  int16_t *second_samples = NULL;
  if (samples == s_both_mics_buffer && sample_count == 2 * expected_samples) {
    // Take the two apart: the first into the encoder's own buffer, as when it records alone, and
    // the second down to the front of this one.
    int16_t *const first = voice_speex_get_frame_buffer();
    for (size_t i = 0; i < expected_samples; i++) {
      first[i] = samples[2 * i];
      samples[i] = samples[2 * i + 1];
    }
    second_samples = samples;
    samples = first;
    sample_count = expected_samples;
  }
  if (prv_tend_second_mic_locked()) {
    pbl_sys_work_call(prv_retry_second_mic_system_task_cb, NULL);
  }
#endif
  if (sample_count != expected_samples) {
    pbl_mutex_unlock(&s_lock);
    return;
  }

  bool schedule_drain = false;
  bool suppressed = false;
  if (recording) {
    const uint64_t now = pbl_uptime_ticks();
    if (s_pending_resume_gap_reason == 0) { // the gap of a pause covers all the time up to now
      s_busy_lost_samples += mic_source_lost_before_frame();
    }
    prv_finish_gap_pause_locked(now);
    s_last_frame_end_ticks = now;
    suppressed = prv_maybe_suppress_silence_locked(samples, sample_count, &schedule_drain);
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  s_work.prepare += pbl_cycle_get_32() - prepare;
  ++s_work.input;
  s_work.quiet += suppressed;
  s_work.held += recording && prv_holding_locked();
#endif
  if (recording && suppressed && !ptt) {
    const bool park_suppressed = prv_note_offline_frame_locked();
    if (prv_holding_locked()) {
      schedule_drain = false; // the quiet's gap waits for the burst like the audio does
    }
    pbl_mutex_unlock(&s_lock);
    if (schedule_drain) {
      prv_post_drain_cb();
    }
    if (park_suppressed) {
      pbl_sys_work_call(prv_park_capture_system_task_cb, NULL);
    }
    return;
  }

  // A question is never silence-skipped: it is encoded even when the recording skips the frame.
  uint8_t encoded[AUDIO_COMPANION_MAX_ENCODED_FRAME_BYTES];
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  const uint32_t primary = pbl_cycle_get_32();
#endif
  const int encoded_bytes = voice_speex_encode_frame(samples, encoded, sizeof(encoded));
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  prv_note_encode(primary, &s_work.primary, &s_work.first_calls);
#endif
  if (encoded_bytes <= 0) {
    pbl_mutex_unlock(&s_lock);
    return;
  }

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  const bool post_ptt_send = ptt && prv_ptt_capture_frame_locked(encoded, (uint16_t)encoded_bytes);
#endif

  int frame_bytes = encoded_bytes;
  bool schedule_park = false;
  bool post_loss_alert = false;
  bool spooled = false;
  bool post_burst = false;
  if (recording && suppressed) {
    schedule_park = prv_note_offline_frame_locked();
  } else if (recording) {
    spooled = true;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
    if (second_samples && prv_second_mic_fits_locked()) {
      // Behind the first in the same frame, so a gap, a resend or a checkpoint covers both and
      // the two can never slip against each other. Without room for it, the frame is the first's.
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
      const uint32_t secondary = pbl_cycle_get_32();
#endif
      const int second_bytes = voice_speex_second_encode_frame(
          second_samples, encoded + frame_bytes, sizeof(encoded) - frame_bytes);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
      prv_note_encode(secondary, &s_work.secondary, &s_work.second_calls);
#endif
      if (second_bytes > 0) {
        frame_bytes += second_bytes;
      }
    }
#endif
    prv_record_busy_gap_locked(false);
    const uint32_t sequence = s_next_sequence++;
    const uint64_t sample_index = s_next_sample_index;
    s_next_sample_index += expected_samples;
    s_captured_frames++;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
    const uint32_t store = pbl_cycle_get_32();
#endif
    const bool stored = audio_companion_spool_push_both(
        sequence, sample_index, encoded, (uint16_t)encoded_bytes, (uint16_t)frame_bytes);
    (void)stored;
    if (s_captured_frames % SPOOL_MAKE_ROOM_FRAMES == 0 && prv_spool_at_reserve_locked()) {
      // The second microphone's audio makes way for the first's, the oldest first and no more of
      // it than the first needs.
      audio_companion_spool_drop_second();
    }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
    s_work.store += pbl_cycle_get_32() - store;
    s_work.stored += stored;
#endif

    if (prv_session_ready_locked()) {
      // Keep any drain already requested by silence suppression: exiting suppression must flush
      // the recorded gap (and the resuming frame) promptly. The drain timer is stopped while
      // suppressing, so overwriting this would strand the gap until enough frames re-accumulate.
      schedule_drain = schedule_drain ||
                       (audio_companion_spool_frames_pending_send() >= DRAIN_PUSH_THRESHOLD_FRAMES);
    }
    schedule_park = prv_note_offline_frame_locked();
    if (prv_holding_locked()) {
      // Held: nothing goes out until the hold ends, early only if the spool or the gap table
      // fills toward dropping anything. Counted on what is unsent: audio sent and not yet
      // confirmed is the receiver's to free, and bursting would not free it.
      AudioCompanionSpoolStats spool;
      audio_companion_spool_get_stats(&spool);
      const bool spool_filling = (uint64_t)spool.current_bytes * 100 >=
                                     (uint64_t)spool.capacity_bytes * HOLD_SPOOL_BURST_PERCENT &&
                                 (uint64_t)spool.frames_pending_send * 2 >= spool.frames_queued;
      const bool gaps_filling = audio_companion_spool_pending_gap_count() * 100 >=
                                AUDIO_COMPANION_MAX_PENDING_GAPS * HOLD_GAPS_BURST_PERCENT;
      if ((spool_filling || gaps_filling) && !s_burst_post_pending) {
        s_burst_post_pending = true;
        post_burst = true; // not from here: the mic path must not touch the transport
      }
      schedule_drain = false;
    } else if (schedule_drain && prv_session_ready_locked()) {
      prv_start_drain_timer_locked();
    }
    post_loss_alert = prv_maybe_alert_loss_locked();
  }
  pbl_mutex_unlock(&s_lock);

  if (spooled) {
    // Outside s_lock: the trial has a lock of its own, and nothing it does is the recording's.
    audio_companion_memory_trial_note_frame((size_t)frame_bytes);
  }
  if (schedule_drain) {
    prv_post_drain_cb();
  }
  if (post_burst) {
    pbl_sys_work_call(prv_begin_burst_system_task_cb, NULL);
  }
  if (schedule_park) {
    pbl_sys_work_call(prv_park_capture_system_task_cb, NULL);
  }
  if (post_loss_alert) {
    pbl_sys_work_call(prv_loss_alert_system_task_cb, NULL);
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  if (post_ptt_send) {
    pbl_mutex_lock(&s_lock, PBL_FOREVER);
    prv_ptt_post_send_locked();
    pbl_mutex_unlock(&s_lock);
  }
#endif
}

// ---- Stream / drain ----

static void prv_send_stream_start_locked(void) {
  const AudioCompanionStreamStartMsg params = {
    .protocol_version = s_session.granted_proto_version,
    .stream_id = s_stream_id,
    .codec_id = AudioCompanionCodecSpeexWideband,
    .channels = 1,
    .frame_samples = AUDIO_COMPANION_DEFAULT_FRAME_SAMPLES,
    .sample_rate_hz = AUDIO_COMPANION_DEFAULT_SAMPLE_RATE_HZ,
    .bit_rate_bps = VOICE_SPEEX_BIT_RATE,
    .frame_duration_ms = AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS,
    .start_time_ms = s_stream_start_time_ms,
    .start_monotonic_ms = s_stream_start_monotonic_ms,
    .flags = s_stream_resumed ? AUDIO_COMPANION_STREAM_START_FLAG_RESUME : 0,
  };
  uint8_t buf[sizeof(AudioCompanionStreamStartMsg)];
  const size_t len = audio_companion_protocol_build_stream_start(buf, sizeof(buf), &params);
  if (pbl_bt_audio_companion_notify_data(buf, len)) {
    PBL_LOG_INFO("Audio companion stream start sent (stream_id=%" PRIu32 ")", s_stream_id);
    s_need_stream_start = false;
  } else {
    s_send_backpressure_events++;
  }
}

static void prv_send_stream_stop_locked(uint8_t reason) {
  if (!s_stream_active) {
    return;
  }
  const AudioCompanionStreamStopMsg params = {
    .stream_id = s_stream_id,
    .reason = reason,
    .final_sequence = (s_next_sequence > 0) ? (s_next_sequence - 1) : 0,
    .final_sample_index = s_next_sample_index,
    .counters_crc_or_zero = 0,
  };
  uint8_t buf[sizeof(AudioCompanionStreamStopMsg)];
  const size_t len = audio_companion_protocol_build_stream_stop(buf, sizeof(buf), &params);
  if (prv_session_ready_locked()) {
    pbl_bt_audio_companion_notify_data(buf, len);
  }
}

static bool prv_send_one_pending_gap_locked(void) {
  AudioCompanionSpoolPendingGap gap;
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  if (!audio_companion_spool_take_pending_gap(&gap)) {
    return true;
  }
  const AudioCompanionStreamGapMsg params = {
    .stream_id = s_stream_id,
    .first_missing_sequence = gap.first_missing_sequence,
    .missing_frame_count = gap.missing_frame_count,
    .first_missing_sample_index = gap.first_missing_sample_index,
    .reason = gap.reason,
    .watch_drop_counter = stats.dropped_overflow_frames,
  };
  uint8_t buf[sizeof(AudioCompanionStreamGapMsg)];
  const size_t len = audio_companion_protocol_build_stream_gap(buf, sizeof(buf), &params);
  if (!pbl_bt_audio_companion_notify_data(buf, len)) {
    // Put it back so it is not lost; resend on the next drain.
    audio_companion_spool_record_gap(gap.first_missing_sequence, gap.missing_frame_count,
                                     gap.first_missing_sample_index, gap.reason);
    s_send_backpressure_events++;
    return false;
  }
  return true;
}

//! Flush every queued gap record, not one per slice. A gap notification is 26 bytes -- a tenth of
//! a data batch -- and holding records back is what let the pending table fill up in the first
//! place, which is where gap ranges used to lose their meaning. Bounded by the table size.
static bool prv_send_pending_gaps_locked(void) {
  for (uint32_t i = 0; i < AUDIO_COMPANION_MAX_PENDING_GAPS; i++) {
    if (!audio_companion_spool_has_pending_gap()) {
      return true;
    }
    if (!prv_send_one_pending_gap_locked()) {
      return false;
    }
  }
  return true;
}

static bool prv_send_data_batch_locked(void) {
  const uint16_t mtu = pbl_bt_audio_companion_get_effective_mtu();
  if (mtu < sizeof(AudioCompanionStreamDataHeader) + 8) {
    return false;
  }
  const size_t max_message_bytes = (size_t)mtu - 3;

  // One stack buffer, not two: peek frames straight into the space after the header so this
  // runs in ~512 B on the 4 KB KernelBG stack (a second staging buffer + the NimBLE notify call
  // chain made the old frame uncomfortably deep).
  uint8_t message[512];
  const size_t header_size = sizeof(AudioCompanionStreamDataHeader);
  uint32_t first_sequence = 0;
  uint64_t first_sample_index = 0;
  uint8_t frame_count = 0;
  size_t payload_len = 0;

  const size_t budget = (max_message_bytes < sizeof(message)) ? max_message_bytes : sizeof(message);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  const uint32_t pack = pbl_cycle_get_32();
#endif
  if (!audio_companion_spool_peek_batch(budget, header_size, &first_sequence, &first_sample_index,
                                        &frame_count, message + header_size,
                                        sizeof(message) - header_size, &payload_len)) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
    s_work.pack += pbl_cycle_get_32() - pack;
#endif
    return false;
  }

  const size_t header_len = audio_companion_protocol_build_stream_data_header(
      message, header_size, s_stream_id, first_sequence, first_sample_index, frame_count, 0);
  // peek_batch reserved exactly header_size up front and wrote the payload right after it.
  PBL_ASSERTN(header_len == header_size && header_len + payload_len <= sizeof(message));

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  const uint32_t submit = pbl_cycle_get_32();
  s_work.pack += submit - pack;
#endif
  const bool accepted = pbl_bt_audio_companion_notify_data(message, header_len + payload_len);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  s_work.submit += pbl_cycle_get_32() - submit;
  if (accepted) {
    ++s_work.batches;
    s_work.frames += frame_count;
    s_work.bytes += header_len + payload_len;
    if (s_any_sent && s_highest_sent_sequence >= first_sequence) {
      const uint32_t previous = s_highest_sent_sequence - first_sequence + 1;
      s_work.replayed += previous < frame_count ? previous : frame_count;
    }
  } else {
    ++s_work.refused;
  }
#endif
  if (!accepted) {
    s_send_backpressure_events++;
    return false;
  }
  audio_companion_spool_mark_sent_through(first_sequence + frame_count - 1);
  s_sent_frames += frame_count;
  if (!s_any_sent || first_sequence + frame_count - 1 > s_highest_sent_sequence) {
    s_highest_sent_sequence = first_sequence + frame_count - 1;
  }
  s_any_sent = true;
  return true;
}

//! Bookkeeping shared by every "the receiver is not listening any more" path: a real BLE
//! disconnect, an unanswered liveness window, an unanswered silence probe.
//!
//! Rebasing the overflow baseline is what lets prv_mic_data_handler() tell "the spool is filling
//! because nobody is draining it" from drops that were already there, so it parks the mic exactly
//! once, when the spool actually saturates. Rewinding the unsent frames is what makes the audio
//! buffered during the outage survive: on reattach the stream is re-announced and those frames go
//! out ahead of anything new. Keeping the two together in one place is deliberate — they were
//! previously only on the disconnect path, and the liveness path's divergence from it is what
//! turned a suspended iOS app into a stopped microphone.
static void prv_note_receiver_gone_locked(void) {
  // Starts the offline clock; prv_note_receiver_activity_locked() stops it.
  if (s_offline_since_ms == 0) {
    s_offline_since_ms = prv_uptime_ms();
  }
  if (!s_stream_active) {
    return;
  }
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  s_offline_baseline_dropped = stats.dropped_overflow_frames;
  audio_companion_spool_rewind_unsent();
}

//! Stop TRANSMITTING when a streaming session has heard nothing from the receiver for too long.
//! Runs off the drain timer (active only while streaming). Catches the case where the receiver
//! vanished without the watch seeing a BLE disconnect, so the radio would otherwise talk forever
//! to nobody.
//!
//! It deliberately does NOT stop the microphone, and that distinction is the whole point.
//!
//! A silent receiver is not the same thing as an absent one. On iOS the app is regularly
//! suspended, jettisoned under memory pressure, or relaunched in the background, and in every one
//! of those cases it comes back within seconds to tens of seconds and reattaches to this stream.
//! This check used to call prv_stop_capture_locked() outright, so fifteen seconds of phone silence
//! threw away the microphone — and then the two ends deadlocked, because a suspended
//! bluetooth-central app is only ever woken BY the notifications that had just stopped. The user
//! saw a watch that recorded almost nothing unless they were holding the phone with the app open.
//!
//! The watch already knows how to survive a receiver that is not listening: an ordinary BLE
//! disconnect keeps capturing into the spool and parks the mic only once the spool starts dropping
//! (prv_park_capture_system_task_cb). A suspended receiver deserves exactly that treatment and no
//! worse, so do the same bookkeeping a disconnect does — rebase the overflow baseline, rewind the
//! unsent frames so they are resent on reattach — and let prv_reevaluate_locked() fall through to
//! the brief-disconnect bridge. Battery is still bounded: the drain timer stops immediately, and
//! the mic stops on its own once the spool saturates.
static void prv_check_receiver_liveness_locked(void) {
  if (s_state != AudioCompanionServiceStateStreaming || s_receiver_presumed_gone ||
      s_silence_suppressing || prv_holding_locked()) {
    return; // a holding receiver is asleep on purpose; a burst gives it the window afresh
  }
  if ((prv_uptime_ms() - s_last_receiver_activity_ms) < RECEIVER_LIVENESS_TIMEOUT_MS) {
    return;
  }
  PBL_LOG_WRN("Audio companion: no receiver activity for %ums; spooling until it returns",
              (unsigned)RECEIVER_LIVENESS_TIMEOUT_MS);
  s_receiver_presumed_gone = true;
  s_receiver_gone_count++;
  prv_note_receiver_gone_locked();
  prv_reevaluate_locked(); // session no longer ready -> AuthorizedIdle, drain timer stops
}

//! AIMD pacing for the per-slice burst (see DRAIN_MAX_BATCHES_CATCH_UP). The transport refusing a
//! notification is the only honest signal that the link is at its limit, so treat it as the
//! decrease trigger and retreat all the way to the base burst.
static void prv_update_drain_burst_locked(bool refused, bool burst_cap_bound) {
  const uint32_t previous = s_drain_burst_cap;
  if (refused || !burst_cap_bound ||
      audio_companion_spool_frames_pending_send() < DRAIN_BURST_BACKLOG_FRAMES) {
    s_drain_burst_cap = DRAIN_MAX_BATCHES_PER_CALL;
  } else if (s_drain_burst_cap < DRAIN_MAX_BATCHES_CATCH_UP) {
    s_drain_burst_cap += DRAIN_BURST_STEP;
    if (s_drain_burst_cap > DRAIN_MAX_BATCHES_CATCH_UP) {
      s_drain_burst_cap = DRAIN_MAX_BATCHES_CATCH_UP;
    }
  }
  if (s_drain_burst_cap != previous) {
    PBL_LOG_DBG("Audio companion drain burst %u -> %u (backlog=%" PRIu32 "%s)", (unsigned)previous,
                (unsigned)s_drain_burst_cap, audio_companion_spool_frames_pending_send(),
                refused ? ", refused" : "");
  }
}

//! Sends at most s_drain_burst_cap notifications and returns. Anything still queued --
//! because the batch cap was hit or because we stopped on BLE backpressure -- is picked up by the
//! repeating drain timer, which is what paces us against the transport.
static void prv_drain_locked(void) {
  prv_check_receiver_liveness_locked();
  audio_companion_spool_apply_pressure_policy();
  if (!prv_session_ready_locked() || !s_stream_active) {
    if (s_state != AudioCompanionServiceStateStreaming) {
      // A pause's flush with nobody left to send to. A stop waiting on it keeps its stream for
      // the receiver's return.
      prv_stop_drain_timer_locked();
    }
    return;
  }
  if (prv_holding_locked()) {
    prv_stop_drain_timer_locked(); // nothing goes out until the hold ends
    return;
  }
  if (s_bursting && !s_burst_heard &&
      (prv_uptime_ms() - s_burst_started_ms) >= RECEIVER_LIVENESS_TIMEOUT_MS) {
    // A burst nobody answered: presumed gone, in any state, as the liveness check does.
    PBL_LOG_WRN("Audio companion: burst unanswered; spooling until the receiver returns");
    s_bursting = false;
    s_receiver_presumed_gone = true;
    s_receiver_gone_count++;
    prv_note_receiver_gone_locked();
    prv_reevaluate_locked();
    return;
  }
  if (s_state != AudioCompanionServiceStateStreaming && !s_bursting &&
      time_get_uptime_seconds() >= s_pause_flush_until_s) {
    // A pause's flush that the receiver keeps refusing. The audio stays in the spool.
    PBL_LOG_DBG("Audio companion: pause flush stopped with %" PRIu32 " frames unsent",
                audio_companion_spool_frames_pending_send());
    prv_stop_drain_timer_locked();
    prv_finish_flush_locked();
    return;
  }
  if (s_need_stream_start) {
    prv_send_stream_start_locked();
    if (s_need_stream_start) {
      prv_update_drain_burst_locked(true, false);
      return; // backpressure; retry on next drain
    }
    prv_send_stream_time_locked(true); // ahead of whatever waited in the spool
    if (prv_hold_wanted_locked() && !s_bursting && s_hold_started_s == 0) {
      // Announced to a receiver that wants audio held: what waited goes out first, as a burst,
      // and the hold begins when it is done. It has just spoken (that is how it got here).
      s_bursting = true;
      s_burst_heard = true;
      s_burst_started_ms = prv_uptime_ms();
    }
  }
  if (!prv_send_pending_gaps_locked()) {
    prv_update_drain_burst_locked(true, false);
    return;
  }
  const uint32_t burst_cap = s_drain_burst_cap;
  uint32_t batches_sent = 0;
  bool refused = false;
  if (audio_companion_spool_frames_pending_send() > 0) {
    prv_send_stream_time_locked(false);
  }
  while (audio_companion_spool_frames_pending_send() > 0) {
    if (!prv_send_data_batch_locked()) {
      refused = true; // BLE backpressure: the drain timer will retry shortly
      break;
    }
    if (++batches_sent >= burst_cap) {
      break; // Burst cap: the drain timer continues within DRAIN_PERIOD_MS.
    }
  }
  prv_update_drain_burst_locked(refused, batches_sent >= burst_cap);
  if (batches_sent > 0) {
    if (s_pause_flush_until_s != 0) {
      s_pause_flush_until_s = time_get_uptime_seconds() + PAUSE_FLUSH_MAX_S;
    }
    // Audio just went out, so the receiver is awake: the one time counters cost it nothing.
    prv_send_watch_stats_locked(AudioCompanionWatchStatsReasonPeriodic, false);
  }
  if (s_bursting && s_burst_heard && prv_only_a_tail_waits_locked()) {
    // Everything held has gone out: hold again.
    const uint64_t took_ms = prv_uptime_ms() - s_burst_started_ms;
    if (took_ms > s_longest_burst_ms) {
      s_longest_burst_ms = (uint32_t)PBL_MIN(took_ms, UINT32_MAX);
    }
    PBL_LOG_DBG("Audio companion: burst done in %" PRIu32 " ms", (uint32_t)took_ms);
    s_bursting = false;
    prv_cancel_catch_up_burst_locked();
    prv_update_ble_responsiveness_locked();
    prv_update_hold_locked();
    if (prv_holding_locked()) {
      return;
    }
  }
  if (s_state != AudioCompanionServiceStateStreaming && !s_bursting &&
      audio_companion_spool_frames_pending_send() == 0 &&
      !audio_companion_spool_has_pending_gap()) {
    // Capture is paused and what the spool held has gone out (prv_pause_drain_locked).
    prv_stop_drain_timer_locked();
    prv_finish_flush_locked();
    return;
  }
  if (s_catch_up_burst && prv_only_a_tail_waits_locked()) {
    prv_cancel_catch_up_burst_locked();
    prv_update_ble_responsiveness_locked();
  } else if (s_state == AudioCompanionServiceStateStreaming &&
             audio_companion_spool_frames_pending_send() >= CATCH_UP_BACKLOG_FRAMES) {
    prv_begin_catch_up_burst_locked();
  }
  if (s_silence_suppressing && audio_companion_spool_frames_pending_send() == 0 &&
      !audio_companion_spool_has_pending_gap()) {
    prv_stop_drain_timer_locked();
    // Stopping this timer also stops the only caller of prv_check_receiver_liveness_locked().
    // Hand that job to the probe rather than leaving the microphone unwatched for the whole
    // quiet, which on a real device is minutes or hours.
    if (!s_silence_probe_outstanding) {
      prv_arm_silence_probe_locked(SILENCE_PROBE_INTERVAL_MS);
    }
  }
}

static void prv_drain_system_task_cb(void *data) {
  pbl_mutex_lock(&s_drain_post_lock, PBL_FOREVER);
  s_drain_cb_pending = false;
  pbl_mutex_unlock(&s_drain_post_lock);

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  prv_drain_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending(); // the liveness check above can drop capture intent
  // Deliberately no re-post when frames remain: the repeating drain timer picks the backlog up
  // within DRAIN_PERIOD_MS. Re-posting here made the batch cap meaningless -- KernelBG looped
  // straight back into another burst -- which is what held the IPC ring full continuously.
}

//! Queue a drain on the system task, coalescing so at most one drain callback is ever outstanding.
//! The audio path posts a drain on (roughly) every push threshold and every drain-timer tick;
//! without coalescing those would pile up on the shared, 30-deep system-task queue and a transient
//! KernelBG stall could overflow it, which the OS treats as a fatal EventQueueFull reboot. Must be
//! called without s_lock held.
static void prv_post_drain_cb(void) {
  if (!s_initialized) {
    return;
  }
  pbl_mutex_lock(&s_drain_post_lock, PBL_FOREVER);
  const bool already_pending = s_drain_cb_pending;
  s_drain_cb_pending = true;
  pbl_mutex_unlock(&s_drain_post_lock);
  if (!already_pending) {
    pbl_sys_work_call(prv_drain_system_task_cb, NULL);
  }
}

//! The drain timer repeats: it re-arms from its own function while running, which s_lock orders
//! against a stop, so a stop that lands while it runs is never undone.
static bool s_drain_timer_running;

static void prv_drain_timer_cb(struct pbl_work *work) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_drain_timer_running) {
    const bool backlog = audio_companion_spool_frames_pending_send() >= DRAIN_BURST_BACKLOG_FRAMES;
    pbl_delayed_work_schedule_next(
        &s_drain_timer, pbl_ms_to_ticks(backlog ? DRAIN_BACKLOG_PERIOD_MS : DRAIN_PERIOD_MS));
  }
  pbl_mutex_unlock(&s_lock);
  prv_post_drain_cb();
}

static void prv_start_drain_timer_locked(void) {
  // The drain timer calls the liveness check itself, so the probe has nothing left to cover.
  prv_stop_silence_probe_locked();
  s_drain_timer_running = true;
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_drain_timer, PBL_MSEC(DRAIN_PERIOD_MS));
}

static void prv_stop_drain_timer_locked(void) {
  s_drain_timer_running = false;
  s_pause_flush_until_s = 0;
  pbl_delayed_work_cancel(&s_drain_timer);
}

static void prv_stop_silence_probe_locked(void) {
  s_silence_probe_outstanding = false;
  pbl_delayed_work_cancel(&s_silence_probe_timer);
}

//! Runs on the system task: sends the probe, or acts on one that was never answered.
static void prv_silence_probe_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_state != AudioCompanionServiceStateStreaming || !s_silence_suppressing ||
      !prv_session_ready_locked() || prv_holding_locked()) {
    // Conditions moved on under us (audio resumed, the session went away, a hold began, which
    // probes nobody: the receiver is asleep on purpose). Nothing to probe.
    prv_stop_silence_probe_locked();
  } else if (s_silence_probe_outstanding) {
    // We spoke to the receiver and it did not answer within the liveness window. Stop
    // transmitting and fall back to AuthorizedIdle, exactly as the drain-driven check does — and
    // for the same reason, WITHOUT stopping the microphone. An unanswered probe most often means
    // an iOS app that iOS has suspended or jettisoned, which comes back; the spool bridges the
    // gap and parks the mic on its own if it does not.
    PBL_LOG_WRN("Audio companion: silence probe unanswered; spooling until the receiver returns");
    s_silence_probe_outstanding = false;
    s_receiver_presumed_gone = true;
    s_receiver_gone_count++;
    prv_note_receiver_gone_locked();
    prv_reevaluate_locked();
  } else {
    PBL_LOG_DBG("Audio companion: probing the receiver during suppressed silence");
    s_silence_probe_outstanding = true;
    // Any control notification will do; the state push is the one that also tells a receiver
    // whose picture has gone stale what we are actually doing.
    prv_send_state_changed_locked();
    prv_arm_silence_probe_locked(RECEIVER_LIVENESS_TIMEOUT_MS);
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending(); // the branch above can drop capture intent
}

static void prv_silence_probe_timer_cb(struct pbl_work *work) {
  prv_silence_probe_system_task_cb(NULL);
}

//! The way back out of a stationary mute.
//!
//! Alternates two states on one timer. While MUTED it waits POWER_SAVE_LISTEN_INTERVAL_MS and then
//! unmutes, which lets prv_reevaluate_locked() restart the microphone. While LISTENING it waits
//! POWER_SAVE_LISTEN_WINDOW_MS and then asks prv_room_is_quiet_locked() what it heard: quiet means
//! this really is a nightstand, so mute again; speech means the wrist simply was not moving, so
//! stay up and check again after the next window.
//!
//! Without this, a stationary mute could only end on a shake or a button press — so a conversation
//! that started while someone sat still was lost in its entirety, not merely delayed.
static void prv_power_save_listen_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_runlevel != RunLevel_Stationary || !s_enabled) {
    prv_stop_power_save_listen_locked();
    pbl_mutex_unlock(&s_lock);
    prv_apply_pending();
    return;
  }
  if (s_stationary_muted) {
    // Empty the detector before listening: the verdict must come from THIS window's audio, not
    // from whatever was left in the ring when the microphone was switched off.
    prv_reset_silence_suppression_locked();
    prv_stationary_listen_opening_locked();
    PBL_LOG_DBG("Audio companion: power-save listen window opening");
    s_stationary_muted = false;
    prv_arm_power_save_listen_locked(POWER_SAVE_LISTEN_WINDOW_MS);
  } else {
    // The detector has had a whole window to form a view.
    prv_update_stationary_mute_locked();
    PBL_LOG_DBG("Audio companion: power-save listen window closed; muted=%u",
                (unsigned)s_stationary_muted);
  }
  prv_reevaluate_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

static void prv_power_save_listen_timer_cb(struct pbl_work *work) {
  prv_power_save_listen_system_task_cb(NULL);
}

//! Retries a capture start that failed because the microphone was unavailable.
//!
//! Runs the ordinary state machine rather than poking the driver directly: prv_reevaluate_locked()
//! decides afresh whether capture is wanted (the user may have turned it off, the receiver may
//! have gone, the runlevel may have changed), and prv_apply_pending() does the start with s_lock
//! released, which is the only safe lock order.
static void prv_capture_retry_system_task_cb(void *data) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
  if (mic_manager_get_owner() == MicClientDualMicTest) {
    // A clip begun while a still watch had the mic off: asking again would be refused, and tell
    // the receiver so every second. The manager says when the clip is over.
    pbl_mutex_lock(&s_lock, PBL_FOREVER);
    prv_arm_capture_retry_locked();
    pbl_mutex_unlock(&s_lock);
    return;
  }
#endif
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_state != AudioCompanionServiceStatePausedConflict || s_mic_conflict_active) {
    // Either we recovered by another route, or dictation is genuinely holding the mic and owns
    // the un-pause. Either way this retry has nothing to do.
    prv_stop_capture_retry_locked();
    pbl_mutex_unlock(&s_lock);
    return;
  }
  PBL_LOG_DBG("Audio companion: retrying capture after a mic conflict");
  prv_reevaluate_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

static void prv_capture_retry_timer_cb(struct pbl_work *work) {
  prv_capture_retry_system_task_cb(NULL);
}

static void prv_arm_capture_retry_locked(void) {
  s_capture_retry_delay_ms = (s_capture_retry_delay_ms == 0)
                                 ? CAPTURE_RETRY_MIN_MS
                                 : PBL_MIN(s_capture_retry_delay_ms * 2, CAPTURE_RETRY_MAX_MS);
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_capture_retry_timer,
                              PBL_MSEC(s_capture_retry_delay_ms));
}

static void prv_stop_capture_retry_locked(void) {
  s_capture_retry_delay_ms = 0;
  pbl_delayed_work_cancel(&s_capture_retry_timer);
}

static void prv_arm_power_save_listen_locked(uint32_t delay_ms) {
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_power_save_listen_timer, PBL_MSEC(delay_ms));
}

static void prv_stop_power_save_listen_locked(void) {
  pbl_delayed_work_cancel(&s_power_save_listen_timer);
}

static void prv_arm_silence_probe_locked(uint32_t delay_ms) {
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_silence_probe_timer, PBL_MSEC(delay_ms));
}

// ---- Watch statistics, receiver options, and where the spool keeps its audio ----

static void prv_clear_receiver_options_locked(void) {
  s_session.features = 0;
  s_session.max_hold_seconds = 0;
  s_session.presence_changes = false;
  s_stats_last_sent_s = 0;
  s_stream_time_last_sent_s = 0;
}

//! Where the stream's capture clock stands against the watch's wall clock, for a receiver that
//! places audio by it: what waited in the spool then lands when it was recorded, not when it
//! arrived. Sent after every STREAM_START, when the receiver asks, and every
//! STREAM_TIME_INTERVAL_S riding with audio.
static void prv_send_stream_time_locked(bool force) {
  if (!prv_session_ready_locked() || !s_stream_active || s_need_stream_start ||
      (s_session.features & AUDIO_COMPANION_RECEIVER_FEATURE_STREAM_TIME) == 0) {
    return;
  }
  const uint32_t now_s = time_get_uptime_seconds();
  if (!force && s_stream_time_last_sent_s != 0 &&
      (now_s - s_stream_time_last_sent_s) < STREAM_TIME_INTERVAL_S) {
    return;
  }
  // The counters and s_last_frame_end_ticks advance together, a frame at a time, so the pair
  // holds whether the microphone is running, skipping quiet or paused.
  const uint64_t since_ms = (pbl_uptime_ticks() - s_last_frame_end_ticks) * 1000 / PBL_TICK_HZ;
  const uint64_t wall_ms = prv_wall_clock_ms();
  const AudioCompanionStreamTimeMsg params = {
    .stream_id = s_stream_id,
    .sequence = s_next_sequence,
    .sample_index = s_next_sample_index,
    .wall_ms = (wall_ms > since_ms) ? (wall_ms - since_ms) : 0,
  };
  uint8_t buf[sizeof(AudioCompanionStreamTimeMsg)];
  const size_t len = audio_companion_protocol_build_stream_time(buf, sizeof(buf), &params);
  if (pbl_bt_audio_companion_notify_data(buf, len)) {
    s_stream_time_last_sent_s = now_s ? now_s : 1; // never 0 once sent
  }
}

//! The watch's own counters, for the receiver's log. Unasked ones (`force` false) go out at most
//! every WATCH_STATS_MIN_INTERVAL_S, and callers only offer them when the receiver is awake
//! anyway. Sent only to a session that asked (RECEIVER_OPTIONS).
static void prv_send_watch_stats_locked(AudioCompanionWatchStatsReason reason, bool force) {
  if (!s_session.authorized || !s_session.control_subscribed ||
      (s_session.features & AUDIO_COMPANION_RECEIVER_FEATURE_WATCH_STATS) == 0) {
    return;
  }
  const uint32_t now_s = time_get_uptime_seconds();
  if (!force && s_stats_last_sent_s != 0 &&
      (now_s - s_stats_last_sent_s) < WATCH_STATS_MIN_INTERVAL_S) {
    return;
  }

  AudioCompanionSpoolStats spool;
  audio_companion_spool_get_stats(&spool);
  struct mic_source_drop_stats mic;
  mic_source_get_drop_stats(&mic);
  uint16_t flags = 0;
  if (spool.external) {
    flags |= AUDIO_COMPANION_WATCH_STATS_FLAG_SPOOL_EXTERNAL;
  }
  if (s_owns_mic && s_record_capture) {
    flags |= AUDIO_COMPANION_WATCH_STATS_FLAG_CAPTURING;
  }
  if (prv_hold_wanted_locked() && (s_hold_started_s != 0 || s_bursting)) {
    flags |= AUDIO_COMPANION_WATCH_STATS_FLAG_HOLDING; // held delivery in effect, bursts included
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
  if (s_owns_mic && s_second_encoder_ready) {
    flags |= AUDIO_COMPANION_WATCH_STATS_FLAG_SECOND_MIC;
  }
#endif
  AudioCompanionWatchStatsMsg stats = {
    .uptime_s = now_s,
    .kernel_heap_free_bytes = audio_companion_spool_heap_free_bytes(),
    .spool_capacity_bytes = spool.capacity_bytes,
    .spool_bytes = spool.current_bytes,
    .spool_high_water_bytes = spool.high_water_bytes,
    .spool_frames_queued = spool.frames_queued,
    .spool_frames_unsent = spool.frames_pending_send,
    .spool_dropped_frames = spool.dropped_overflow_frames,
    .spool_check_failures = spool.check_failures,
    .captured_frames = s_captured_frames,
    .sent_frames = s_sent_frames,
    .suppressed_silence_frames = s_suppressed_silence_frames,
    .send_backpressure_events = s_send_backpressure_events,
    .mic_on_seconds =
        (s_mic_on_ms_total + (s_mic_on_since_ms ? (prv_uptime_ms() - s_mic_on_since_ms) : 0)) /
        1000,
    .mic_queue_dropped_ms = mic.dropped_ms,
    .mic_overruns = mic.xruns,
    .receiver_gone_count = s_receiver_gone_count,
    .bursts = s_bursts,
    .longest_burst_ms = s_longest_burst_ms,
    .longest_hold_s = s_longest_hold_s,
    .battery_percent = battery_get_charge_state().charge_percent,
    .reason = (uint8_t)reason,
  };
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  AudioCompanionMemoryTrialStatus trial;
  audio_companion_memory_trial_get_status(&trial);
  if (trial.state == AudioCompanionMemoryTrialStateRunning) {
    flags |= AUDIO_COMPANION_WATCH_STATS_FLAG_TRIAL_RUNNING;
  }
  if (trial.state == AudioCompanionMemoryTrialStateStoppedAfterFault) {
    flags |= AUDIO_COMPANION_WATCH_STATS_FLAG_TRIAL_STOPPED;
  }
  if (trial.state == AudioCompanionMemoryTrialStateRunning ||
      trial.state == AudioCompanionMemoryTrialStateWaiting) {
    flags |= AUDIO_COMPANION_WATCH_STATS_FLAG_TRIAL_ON;
  }
  stats.memory_trial_sessions = trial.sessions;
  stats.memory_trial_written_kib = (uint32_t)(trial.written_bytes / 1024);
  stats.memory_trial_verified_kib = (uint32_t)(trial.verified_bytes / 1024);
  stats.memory_trial_bad_words = trial.bad_words;
#endif
  stats.flags = flags;

  uint8_t buf[sizeof(AudioCompanionWatchStatsMsg)];
  const size_t len = audio_companion_protocol_build_watch_stats(buf, sizeof(buf), &stats);
  if ((size_t)pbl_bt_audio_companion_get_effective_mtu() < len + 3) {
    return; // a notification longer than the link's would arrive cut short
  }
  if (pbl_bt_audio_companion_notify_control(buf, len)) {
    // Never 0 once sent: 0 means "none yet this session".
    s_stats_last_sent_s = now_s ? now_s : 1;
  }
}

bool audio_companion_send_watch_presence(const AudioCompanionWatchPresenceMsg *msg) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  bool settled = true; // nobody is waiting for it
  if (s_session.authorized && s_session.control_subscribed &&
      (s_session.presence_changes || msg->reason == AudioCompanionPresenceReasonRequested)) {
    uint8_t buf[sizeof(*msg)];
    const size_t len = audio_companion_protocol_build_watch_presence(buf, sizeof(buf), msg);
    settled = pbl_bt_audio_companion_notify_control(buf, len);
  }
  pbl_mutex_unlock(&s_lock);
  return settled;
}

//! Moves the spool between the kernel heap and the external RAM. In the external RAM it holds an
//! hour instead of seconds, so audio can be held for bursts and a receiver that is out of reach for
//! a while loses nothing, and the second microphone has room. It goes there, with what it holds,
//! as soon as it may: while someone talks it is never empty, and waiting for that would leave the
//! next dropped link with seconds of room. It goes there only while capture runs and the receiver
//! places audio by STREAM_TIME (one that places it by arrival would file minutes of waiting audio
//! at the wrong time), and not in the first hour after a fault restart. It comes back, empty, as
//! soon as a paused capture's audio has been confirmed, so the memory is not kept powered through a
//! night with the microphone off; audio nobody has confirmed keeps it powered until then.
static void prv_update_spool_backing_locked(void) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL
  const uint32_t now_s = time_get_uptime_seconds();
  const bool want = s_stream_active && s_capture_wanted && s_receiver_places_by_stream_time &&
                    now_s >= s_spool_ram_from_s;
  if (want && !s_spool_holds_ram) {
    if (now_s < s_spool_ram_retry_s) {
      return;
    }
    s_spool_ram_retry_s = now_s + SPOOL_RAM_RETRY_S;
    if (pbl_ram_get(EXTRAM) != 0) {
      PBL_LOG_WRN("Audio companion: the external RAM did not power on; spooling on the heap");
      return;
    }
    uintptr_t base;
    size_t size;
    pbl_ram_get_region(EXTRAM, &base, &size);
    if (size >= (AUDIO_COMPANION_EXTRAM_SPOOL_OFFSET + AUDIO_COMPANION_EXTRAM_SPOOL_BYTES) &&
        audio_companion_spool_set_external_region(
            (void *)(base + AUDIO_COMPANION_EXTRAM_SPOOL_OFFSET),
            AUDIO_COMPANION_EXTRAM_SPOOL_BYTES)) {
      s_spool_holds_ram = true;
      s_spool_ram_retry_s = 0;
      PBL_LOG_DBG("Audio companion: spool in the external RAM");
    } else {
      pbl_ram_put(EXTRAM);
      PBL_LOG_WRN("Audio companion: the spool could not use the external RAM");
    }
  } else if (!want && s_spool_holds_ram) {
    if (audio_companion_spool_set_external_region(NULL, 0)) { // refused while it holds audio
      pbl_ram_put(EXTRAM);
      s_spool_holds_ram = false;
      PBL_LOG_DBG("Audio companion: spool back on the heap");
    }
  }
#endif
}

//! Capture is pausing for a reason of the watch's own. What the spool still holds goes out to a
//! listening receiver first, and the drain stops itself once it is empty (prv_drain_locked).
static void prv_pause_drain_locked(void) {
  const bool waiting = s_stream_active && (audio_companion_spool_frames_pending_send() > 0 ||
                                           audio_companion_spool_has_pending_gap());
  if (waiting && prv_session_ready_locked()) {
    if (!s_drain_timer_running) {
      prv_start_drain_timer_locked();
    }
    if (s_pause_flush_until_s == 0) {
      s_pause_flush_until_s = time_get_uptime_seconds() + PAUSE_FLUSH_MAX_S;
    }
    return;
  }
  prv_stop_drain_timer_locked();
  if (!waiting) {
    prv_finish_flush_locked();
  }
  // Otherwise the receiver went, as when its app closes while the phone keeps the link. Ending the
  // stream here would discard what is held; it goes out when the receiver returns.
}

//! A stop that would end the stream with audio still held: send it first, then end the stream
//! (prv_finish_flush_locked), as a pause does, with the same PAUSE_FLUSH_MAX_S. False when
//! there is nothing to send or nobody to send it to, so the caller ends the stream now.
static bool prv_end_stream_after_flush_locked(uint8_t stop_reason) {
  if (!s_stream_active) {
    return false;
  }
  if (audio_companion_spool_frames_pending_send() == 0 &&
      !audio_companion_spool_has_pending_gap()) {
    prv_end_stream_locked(stop_reason);
    return false;
  }
  if (s_stream_end_reason == 0) {
    // Should recording resume into this stream before it ends, the time off is a gap.
    prv_record_silence_gap_locked();
    prv_begin_gap_pause_locked(AudioCompanionGapReasonUserDisabled);
    PBL_LOG_DBG("Audio companion: sending %" PRIu32 " held frames before the stream ends",
                audio_companion_spool_frames_pending_send());
  }
  s_stream_end_reason = stop_reason;
  // To a listening receiver now; to an absent one when it returns (or when the stream is ended
  // another way), since ending it here would discard what it holds.
  prv_pause_drain_locked();
  return true;
}

//! A pause's flush has finished or given up: end a stream that was waiting for it.
static void prv_finish_flush_locked(void) {
  if (s_stream_end_reason == 0) {
    return;
  }
  const uint8_t reason = s_stream_end_reason;
  s_stream_end_reason = 0;
  prv_end_stream_locked(reason);
  prv_update_spool_backing_locked();
}

//! The receiver asked for audio at most every max_hold_seconds, it places audio by STREAM_TIME,
//! and the spool has the room (external RAM). Only while recording to a listening receiver.
static bool prv_hold_wanted_locked(void) {
  // A stationary mute pauses capture every couple of minutes all night; flushing at each one
  // would wake the receiver as often as streaming did, so the hold carries through it.
  const bool recording_or_muted = s_state == AudioCompanionServiceStateStreaming ||
                                  (s_state == AudioCompanionServiceStatePausedPowerSave &&
                                   s_runlevel == RunLevel_Stationary && s_stream_end_reason == 0);
  return recording_or_muted && prv_session_ready_locked() && s_stream_active &&
         !s_need_stream_start && s_session.max_hold_seconds > 0 &&
         (s_session.features & AUDIO_COMPANION_RECEIVER_FEATURE_STREAM_TIME) != 0 &&
         audio_companion_spool_uses_external_region();
}

//! Nothing waits to be sent but what was recorded since the last slice, which the next burst takes.
//! While frames arrive the spool need never be seen empty: a slice is asked for at
//! DRAIN_PUSH_THRESHOLD_FRAMES, and with both microphones, two frames to a notification, it sends
//! fewer than that. Waiting for empty kept a burst going for as long as somebody talked.
static bool prv_only_a_tail_waits_locked(void) {
  const uint32_t waiting = audio_companion_spool_frames_pending_send();
  const bool recording = s_state == AudioCompanionServiceStateStreaming && !s_silence_suppressing;
  return !audio_companion_spool_has_pending_gap() &&
         (waiting == 0 || (recording && waiting < DRAIN_PUSH_THRESHOLD_FRAMES));
}

//! Audio is being held right now: nothing goes out until the hold ends.
static bool prv_holding_locked(void) {
  return !s_bursting && s_hold_started_s != 0 && prv_hold_wanted_locked();
}

//! Brings delivery in line with what the receiver asked for and what the watch can do: begins a
//! hold when one is wanted, and ends it (sending what it held at once) when it no longer is.
static void prv_update_hold_locked(void) {
  if (prv_hold_wanted_locked()) {
    const uint32_t now_s = time_get_uptime_seconds();
    if (s_bursting) {
      return;
    }
    if (s_hold_started_s != 0) {
      if (s_session.max_hold_seconds < s_hold_armed_s) {
        // Asked for a shorter hold: it ends at the new limit, counted from when it began.
        const uint32_t held_s = now_s - s_hold_started_s;
        const uint32_t left_s =
            (held_s < s_session.max_hold_seconds) ? (s_session.max_hold_seconds - held_s) : 0;
        s_hold_armed_s = s_session.max_hold_seconds;
        pbl_delayed_work_reschedule(&pbl_sys_workq, &s_hold_timer, PBL_MSEC(left_s * 1000));
      }
      return;
    }
    if (!prv_only_a_tail_waits_locked()) {
      // What already waits goes first; the hold begins when it is out.
      prv_begin_burst_locked();
      return;
    }
    s_hold_started_s = now_s ? now_s : 1;
    s_hold_armed_s = s_session.max_hold_seconds;
    pbl_delayed_work_reschedule(&pbl_sys_workq, &s_hold_timer,
                                PBL_MSEC((uint32_t)s_session.max_hold_seconds * 1000));
    prv_stop_drain_timer_locked();
    prv_stop_silence_probe_locked();
    prv_cancel_catch_up_burst_locked();
    prv_update_ble_responsiveness_locked();
    PBL_LOG_DBG("Audio companion: holding audio for up to %u s",
                (unsigned)s_session.max_hold_seconds);
    return;
  }
  if (!s_bursting && s_hold_started_s == 0) {
    return;
  }
  // No longer holding: back to sending as captured, starting with what was held.
  pbl_delayed_work_cancel(&s_hold_timer);
  s_hold_started_s = 0;
  s_bursting = false;
  if (s_state == AudioCompanionServiceStateStreaming && prv_session_ready_locked() &&
      s_stream_active) {
    // It has been quiet on purpose; give it the liveness window from now.
    prv_note_receiver_activity_locked();
    prv_start_drain_timer_locked();
  }
  PBL_LOG_DBG("Audio companion: hold ended; sending as captured");
}

//! The hold is over: everything held goes out now, as fast as the link takes it, and the hold
//! begins again once it has (prv_drain_locked).
static void prv_begin_burst_locked(void) {
  if (s_bursting || !prv_hold_wanted_locked()) {
    return;
  }
  const uint32_t now_s = time_get_uptime_seconds();
  if (s_hold_started_s != 0 && (now_s - s_hold_started_s) > s_longest_hold_s) {
    s_longest_hold_s = now_s - s_hold_started_s;
  }
  pbl_delayed_work_cancel(&s_hold_timer);
  s_hold_started_s = 0;
  s_bursting = true;
  s_burst_started_ms = prv_uptime_ms();
  s_bursts++;
  // The receiver has been asleep on purpose: the liveness window starts now, and the burst
  // does not end until it has answered (prv_drain_locked). A burst with nothing held carries no
  // audio to checkpoint, so it asks, as the silence probe does.
  s_last_receiver_activity_ms = s_burst_started_ms;
  s_burst_heard = false;
  prv_send_state_changed_locked();
  prv_begin_catch_up_burst_locked();
  prv_send_stream_time_locked(true);
  prv_send_watch_stats_locked(AudioCompanionWatchStatsReasonBurst, false);
  prv_start_drain_timer_locked();
  PBL_LOG_DBG("Audio companion: burst of %" PRIu32 " held frames",
              audio_companion_spool_frames_pending_send());
}

static void prv_hold_timer_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (prv_holding_locked()) {
    // Even with nothing held (all quiet), the burst's probe and STREAM_TIME check in.
    prv_begin_burst_locked();
  } else {
    // Fired while something else had the floor (a mic conflict, say): forget this hold, and let
    // a new one start, with its own timer, whenever one is wanted.
    s_hold_started_s = 0;
    prv_update_hold_locked();
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

static void prv_begin_burst_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_burst_post_pending = false;
  if (prv_holding_locked()) {
    prv_begin_burst_locked();
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

static void prv_hold_timer_cb(struct pbl_work *work) {
  prv_hold_timer_system_task_cb(NULL);
}

// ---- State machine ----

static void prv_begin_stream_locked(void) {
  uint32_t id = pbl_rand32();
  if (id == 0) {
    id = 1;
  }
  s_stream_id = id;
  s_next_sequence = 0;
  s_next_sample_index = 0;
  // Captured once here and resent verbatim on every re-announcement: a RESUME STREAM_START
  // must describe the same stream, and the receiver keys reattachment off a stable identity.
  s_stream_start_time_ms = prv_wall_clock_ms();
  s_stream_start_monotonic_ms = prv_uptime_ms();
  s_offline_baseline_dropped = 0;
  s_alert_baseline_dropped = 0;
  s_pending_resume_gap_reason = 0; // a fresh stream carries no pending gap
  s_any_sent = false;
  s_highest_sent_sequence = 0;
  s_last_frame_end_ticks = pbl_uptime_ticks();
  s_busy_lost_samples = 0;
  s_busy_gap_at_s = 0;
  prv_reset_silence_suppression_locked();
  audio_companion_spool_reset();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL
  s_spool_ram_retry_s = 0; // a new stream asks the external RAM again
#endif
  s_stream_active = true;
  s_need_stream_start = true;
  s_stream_resumed = false;            // a fresh stream begins at sequence 0
  prv_note_receiver_activity_locked(); // arm the liveness watchdog from stream start
}

//! Re-announce an already-running stream to a freshly (re)attached receiver. The receiver is a new
//! GATT session with no stream context, so it would silently drop resumed STREAM_DATA unless we
//! resend STREAM_START first. The RESUME flag tells it to take the first frame's sequence as the
//! contiguity base; rewinding makes every un-checkpointed frame resend, so buffered audio that
//! piled up while the receiver was away is delivered instead of lost.
static void prv_request_stream_reannounce_locked(void) {
  if (!s_stream_active) {
    return;
  }
  s_need_stream_start = true;
  s_stream_resumed = true;
  audio_companion_spool_rewind_unsent();
  prv_begin_catch_up_burst_locked();
}

static void prv_end_stream_locked(uint8_t stop_reason) {
  if (!s_stream_active) {
    return;
  }
  prv_record_silence_gap_locked();
  prv_record_busy_gap_locked(true);
  if (prv_session_ready_locked() && !s_need_stream_start) {
    // Audio still waiting to be sent is about to be discarded with the spool: say so.
    audio_companion_spool_report_unsent_as_lost(s_any_sent, s_highest_sent_sequence);
    // Flush all of them: the spool reset below discards whatever is left, so a record held back
    // here is loss the receiver never hears about.
    prv_send_pending_gaps_locked();
  }
  prv_send_stream_stop_locked(stop_reason);
  s_stream_active = false;
  s_stream_end_reason = 0;
  s_need_stream_start = false;
  s_pending_resume_gap_reason = 0;
  prv_reset_silence_suppression_locked();
  audio_companion_spool_reset();
}

//! Single decision point for the recording: derives the externally visible state and the
//! capture/stream activity from the current inputs. prv_reevaluate_locked() adds push-to-talk.
static void prv_reevaluate_recording_locked(void) {
  if (!s_initialized) {
    return;
  }
  audio_companion_spool_apply_pressure_policy();

  // The current receiver session is no longer ready (disconnect, unsubscribe, or liveness
  // watchdog): the next ready transition must re-announce the stream to whatever attaches.
  if (!prv_session_ready_locked()) {
    s_stream_attached = false;
  }

  // A ready session that has not been told about the active stream must hear STREAM_START
  // before any frame or gap record -- WHATEVER the capture state. This used to live only in the
  // streaming branch at the bottom, so a receiver that authorized while capture was paused
  // (power save, low battery, a policy pause, a mic conflict) returned from one of the pause
  // branches with `s_stream_attached` false and `s_need_stream_start` false, and the next
  // drain handed it the spool's frames and pending gaps for a stream it had never heard of.
  // The phone (a fresh process on the same BLE connection, re-authorizing into a stationary
  // mute on 2026-09-09) had nothing to attach 686 frames to, dropped six gap notices, and
  // rebuilt the whole link to recover. Announcing here costs nothing: the drain sends the
  // start before anything else, and the pause branches below still stop capture as before.
  if (prv_session_ready_locked() && s_stream_active && !s_stream_attached) {
    prv_request_stream_reannounce_locked();
    s_stream_attached = true;
  }

  if (!s_enabled) {
    const bool flushing = prv_end_stream_after_flush_locked(AudioCompanionStopReasonUserDisabled);
    prv_stop_capture_locked();
    prv_set_state_locked(AudioCompanionServiceStateDisabled);
    if (!flushing) {
      prv_stop_drain_timer_locked();
    }
    return;
  }

  if (s_error) {
    prv_stop_capture_locked();
    prv_stop_drain_timer_locked();
    prv_set_state_locked(AudioCompanionServiceStateError);
    return;
  }

  if (s_mic_conflict_active) {
    // Capture intent was already dropped in mic_conflict_begin; repeat it so the intent is
    // unambiguous however this branch was reached.
    prv_stop_capture_locked();
    prv_stop_drain_timer_locked();
    prv_set_state_locked(AudioCompanionServiceStatePausedConflict);
    return;
  }

  if (s_low_battery) {
    if (s_owns_mic) {
      prv_record_silence_gap_locked();
      prv_begin_gap_pause_locked(AudioCompanionGapReasonLowBattery);
    }
    prv_stop_capture_locked();
    prv_set_state_locked(AudioCompanionServiceStatePausedLowBattery);
    prv_pause_drain_locked();
    return;
  }

  if (s_receiver_pause_requested || s_receiver_flags_pause) {
    if (s_owns_mic) {
      prv_record_silence_gap_locked();
      prv_begin_gap_pause_locked(AudioCompanionGapReasonUserDisabled);
    }
    prv_stop_capture_locked();
    prv_set_state_locked(AudioCompanionServiceStatePausedPolicy);
    prv_pause_drain_locked(); // the receiver asked, so it is awake: what is held goes now
    return;
  }

  if (prv_power_save_active_locked()) {
    if (s_owns_mic) {
      prv_record_silence_gap_locked();
      prv_begin_gap_pause_locked(AudioCompanionGapReasonPowerSave);
    }
    prv_stop_capture_locked();
    prv_set_state_locked(AudioCompanionServiceStatePausedPowerSave);
    if (!prv_hold_wanted_locked()) {
      prv_pause_drain_locked();
    }
    return;
  }

  if (prv_session_ready_locked()) {
    s_stream_end_reason = 0; // recording again before a stop's flush finished: same stream
    s_pause_flush_until_s = 0;
    if (!s_stream_active) {
      prv_begin_stream_locked();
    } else {
      // A fresh session's re-announcement (reconnect or liveness revival) was requested above,
      // ahead of the pause branches. A pending pause gap (a parked disconnect, power save) is
      // recorded with the first frame capture delivers, so it covers the mic's start too.
    }
    s_stream_attached = true;
    // Capture intent only; prv_apply_capture() takes the mic once s_lock is dropped, and parks on
    // PausedConflict if the driver is unavailable (dictation also fires the conflict hook).
    prv_start_capture_locked();
    prv_start_drain_timer_locked();
    prv_set_state_locked(AudioCompanionServiceStateStreaming);
    return;
  }

  // Enabled but no ready receiver session.
  prv_stop_drain_timer_locked();
  if (s_owns_mic && s_stream_active) {
    // Brief-disconnect bridge: keep capturing into the spool until overflow
    // (the mic handler parks capture when dropping starts).
    prv_set_state_locked(s_session.authorized ? AudioCompanionServiceStateAuthorizedIdle
                                              : AudioCompanionServiceStateIdle);
    return;
  }
  prv_record_silence_gap_locked();
  prv_stop_capture_locked();
  prv_set_state_locked(s_session.authorized ? AudioCompanionServiceStateAuthorizedIdle
                                            : AudioCompanionServiceStateIdle);
}

//! The recording's decision, then a held push-to-talk button: the mic stays on for a question
//! whatever the recording decided, unless the mic is taken (dictation) or the service is in
//! error. The mic handler routes frames by s_record_capture, so a question never adds to a
//! recording that is paused or off.
static void prv_reevaluate_locked(void) {
  prv_reevaluate_recording_locked();
  s_record_capture = s_capture_wanted;
  prv_update_spool_backing_locked();
  prv_update_hold_locked();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  if (!s_initialized) {
    return;
  }
  if (prv_ptt_capturing_locked()) {
    if (s_mic_conflict_active || s_error || !prv_ptt_runlevel_allows_locked()) {
      prv_ptt_abandon_locked(AUDIO_COMPANION_ASSISTANT_ERROR_MIC_UNAVAILABLE);
      return;
    }
    s_capture_wanted = true;
    s_owns_mic = true;
  }
#endif
}

// ---- Consent flow ----

static void prv_consent_timeout_system_task_cb(void *data) {
  audio_companion_handle_consent_response(false);
}

static void prv_consent_timer_cb(struct pbl_work *work) {
  prv_consent_timeout_system_task_cb(NULL);
}

static void prv_enable_timeout_system_task_cb(void *data) {
  audio_companion_handle_enable_response(false);
}

static void prv_enable_timer_cb(struct pbl_work *work) {
  prv_enable_timeout_system_task_cb(NULL);
}

static void prv_handle_auth_request_locked(const AudioCompanionAuthRequest *req) {
  const uint8_t granted = (req->proto_version < AUDIO_COMPANION_PROTOCOL_VERSION)
                              ? req->proto_version
                              : AUDIO_COMPANION_PROTOCOL_VERSION;
  if (!s_enabled) {
    prv_send_auth_result_locked(req->request_token, AudioCompanionAuthStatusDeniedDisabled, 0);
    return;
  }

  switch (audio_companion_auth_evaluate(req->receiver_id)) {
    case AudioCompanionAuthEvalMatch:
      PBL_LOG_INFO("Audio companion auth: receiver match, session authorized");
      s_session.authorized = true;
      memcpy(s_session.receiver_id, req->receiver_id, sizeof(s_session.receiver_id));
      s_session.granted_proto_version = granted;
      // An AUTH_REQUEST is by definition a receiver session with NO stream context, so whatever
      // we announced to the previous one does not count. Detaching here is what makes
      // prv_reevaluate_locked() re-announce STREAM_START below.
      s_stream_attached = false;
      prv_send_auth_result_locked(req->request_token, AudioCompanionAuthStatusOk, granted);
      prv_reevaluate_locked();
      prv_moments_post_flush_locked();
      break;
    case AudioCompanionAuthEvalMismatch:
      PBL_LOG_WRN("Audio companion auth denied: receiver mismatch");
      prv_send_auth_result_locked(req->request_token, AudioCompanionAuthStatusDeniedMismatch, 0);
      break;
    case AudioCompanionAuthEvalNoReceiver:
      if (s_consent.pending) {
        // A receiver re-authorizing mid-consent is the SAME receiver on a NEW GATT session -- an
        // app relaunch, or a resync on an ACL the watch never saw drop, either of which happens
        // easily inside the 60 s a person takes to answer the prompt. The consent answer is
        // addressed by request token, so unless we adopt the new one the eventual AUTH_RESULT
        // names a token the app has already forgotten: the app drops the reply, never authorizes,
        // and both sides wait forever. Nothing clears it either -- the consent state is cleared
        // only by a BLE disconnect, which by construction did not happen.
        if (memcmp(req->receiver_id, s_consent.receiver_id, AUDIO_COMPANION_RECEIVER_ID_BYTES) ==
            0) {
          s_consent.request_token = req->request_token;
          s_consent.proto_version = req->proto_version;
          strncpy(s_consent.name, req->name, AUDIO_COMPANION_MAX_RECEIVER_NAME_BYTES);
        }
        prv_send_auth_result_locked(req->request_token, AudioCompanionAuthStatusPendingUserConsent,
                                    0);
        break;
      }
      if (!s_consent_handler) {
        PBL_LOG_WRN("Audio companion auth denied: no consent handler registered");
        prv_send_auth_result_locked(req->request_token, AudioCompanionAuthStatusInvalid, 0);
        break;
      }
      s_consent = (ConsentRequest){
        .pending = true,
        .request_token = req->request_token,
        .proto_version = req->proto_version,
      };
      memcpy(s_consent.receiver_id, req->receiver_id, sizeof(s_consent.receiver_id));
      strncpy(s_consent.name, req->name, AUDIO_COMPANION_MAX_RECEIVER_NAME_BYTES);
      prv_send_auth_result_locked(req->request_token, AudioCompanionAuthStatusPendingUserConsent,
                                  0);
      pbl_delayed_work_reschedule(&pbl_sys_workq, &s_consent_timer, PBL_MSEC(CONSENT_TIMEOUT_MS));
      PBL_LOG_INFO("Audio companion auth: no receiver bound; requesting user consent");
      // NOTE: invoked on the system task with s_lock held. Handlers must defer
      // any UI work to KernelMain and must not call back into this service
      // synchronously.
      s_consent_handler(s_consent.name);
      break;
  }
}

void audio_companion_handle_consent_response(bool granted) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (!s_consent.pending) {
    pbl_mutex_unlock(&s_lock);
    return;
  }
  s_consent.pending = false;
  pbl_delayed_work_cancel(&s_consent_timer);
  PBL_LOG_INFO("Audio companion consent response: %s", granted ? "granted" : "declined");

  const uint8_t token = s_consent.request_token;
  if (granted && audio_companion_auth_store_receiver(s_consent.receiver_id, s_consent.name)) {
    const uint8_t granted_version = (s_consent.proto_version < AUDIO_COMPANION_PROTOCOL_VERSION)
                                        ? s_consent.proto_version
                                        : AUDIO_COMPANION_PROTOCOL_VERSION;
    s_session.authorized = true;
    memcpy(s_session.receiver_id, s_consent.receiver_id, sizeof(s_session.receiver_id));
    s_session.granted_proto_version = granted_version;
    s_stream_attached = false; // fresh receiver session; see prv_handle_auth_request_locked
    prv_send_auth_result_locked(token, AudioCompanionAuthStatusOk, granted_version);
    prv_reevaluate_locked();
    prv_moments_post_flush_locked();
  } else {
    prv_send_auth_result_locked(token, AudioCompanionAuthStatusInvalid, 0);
  }
  memset(&s_consent, 0, sizeof(s_consent));
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

void audio_companion_set_consent_handler(AudioCompanionConsentHandler handler) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_consent_handler = handler;
  pbl_mutex_unlock(&s_lock);
}

static void prv_handle_enable_request_locked(const AudioCompanionEnableRequestMsg *req) {
  if (s_enabled) {
    prv_send_ack_locked(req->request_token, AudioCompanionAckStatusOk);
    return;
  }
  if (s_enable_request.pending) {
    prv_send_ack_locked(req->request_token, AudioCompanionAckStatusBadState);
    return;
  }
  if (!s_enable_handler) {
    prv_send_ack_locked(req->request_token, AudioCompanionAckStatusRejected);
    return;
  }

  s_enable_request = (EnableRequest){
    .pending = true,
    .request_token = req->request_token,
  };
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_enable_timer, PBL_MSEC(CONSENT_TIMEOUT_MS));
  PBL_LOG_INFO("Audio companion: requesting user approval to enable background audio");
  s_enable_handler();
}

void audio_companion_handle_enable_response(bool granted) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (!s_enable_request.pending) {
    pbl_mutex_unlock(&s_lock);
    return;
  }
  const uint8_t token = s_enable_request.request_token;
  s_enable_request.pending = false;
  pbl_delayed_work_cancel(&s_enable_timer);
  PBL_LOG_INFO("Audio companion enable response: %s", granted ? "granted" : "declined");
  if (granted) {
    shell_prefs_set_audio_companion_enabled(true);
    if (!s_enabled) {
      s_enabled = true;
      prv_reevaluate_locked();
    }
    prv_send_ack_locked(token, AudioCompanionAckStatusOk);
  } else {
    prv_send_ack_locked(token, AudioCompanionAckStatusRejected);
  }
  memset(&s_enable_request, 0, sizeof(s_enable_request));
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

void audio_companion_set_enable_handler(AudioCompanionEnableHandler handler) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_enable_handler = handler;
  pbl_mutex_unlock(&s_lock);
}

// ---- Control message handling ----

static void prv_handle_checkpoint_locked(const AudioCompanionCheckpointMsg *checkpoint) {
  if (!s_session.authorized) {
    prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
    return;
  }
  if (!s_stream_active || checkpoint->stream_id != s_stream_id) {
    prv_send_ack_locked(checkpoint->request_token, AudioCompanionAckStatusRejected);
    return;
  }
  audio_companion_spool_trim_through(checkpoint->highest_contiguous_sequence_persisted);
  audio_companion_spool_apply_pressure_policy();
  prv_update_spool_backing_locked();
  prv_update_hold_locked();

  const bool pause_requested =
      (checkpoint->receiver_flags & (AUDIO_COMPANION_RECEIVER_FLAG_PAUSE_REQUESTED |
                                     AUDIO_COMPANION_RECEIVER_FLAG_LOW_STORAGE)) != 0;
  prv_send_ack_locked(checkpoint->request_token, AudioCompanionAckStatusOk);
  if (pause_requested != s_receiver_flags_pause) {
    s_receiver_flags_pause = pause_requested;
    prv_reevaluate_locked();
  }
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
//! Whether a two-microphone clip may be recorded now: background audio is on, nothing more
//! important needs the watch or the microphone, and the battery is not low.
static bool prv_dual_mic_allowed_locked(void) {
  if (!s_enabled || s_error || s_low_battery || s_mic_conflict_active) {
    return false;
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  if (prv_ptt_capturing_locked()) {
    return false;
  }
#endif
  return (s_runlevel == RunLevel_Normal) || (s_runlevel == RunLevel_Stationary);
}

void audio_companion_set_dual_mic_transfer(bool active) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_dual_mic_transfer = active;
  prv_update_ble_responsiveness_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_ble_responsiveness();
}
#endif

static void prv_handle_control_msg_locked(const AudioCompanionControlMsg *msg) {
  switch (msg->msg_id) {
    case AudioCompanionCtrlMsgIdAuthRequest:
      prv_handle_auth_request_locked(&msg->auth_request);
      break;
    case AudioCompanionCtrlMsgIdAuthRevoke:
      if (s_session.authorized && memcmp(msg->auth_revoke.receiver_id, s_session.receiver_id,
                                         AUDIO_COMPANION_RECEIVER_ID_BYTES) == 0) {
        audio_companion_auth_forget_receiver();
        s_moments_count = 0;
        s_receiver_places_by_stream_time = false; // the next receiver speaks for itself
        s_receiver_wants_second_mic = false;
        prv_end_stream_locked(AudioCompanionStopReasonPolicy);
        s_session.authorized = false;
        prv_clear_receiver_options_locked();
        do_not_disturb_set_phone_focus(false);
        prv_send_revoked_locked(AudioCompanionRevokedReasonAppRequested);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MUSE
        audio_companion_muse_receiver_gone();
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
        prv_ptt_receiver_gone_locked();
        watch_actions_receiver_gone();
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
        dual_mic_test_erase();
#endif
        prv_reevaluate_locked();
      } else {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
      }
      break;
    case AudioCompanionCtrlMsgIdCheckpoint:
      prv_handle_checkpoint_locked(&msg->checkpoint);
      break;
    case AudioCompanionCtrlMsgIdMomentSaved:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      prv_moments_saved_locked(&msg->moment_saved);
      break;
    case AudioCompanionCtrlMsgIdPauseRequest:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      prv_send_ack_locked(msg->pause_request.request_token, AudioCompanionAckStatusOk);
      s_receiver_pause_requested = true;
      if (msg->pause_request.reason == AudioCompanionPauseReasonUser) {
        // Explicit user stop: end the stream so the next resume opens a fresh segment instead
        // of replaying the pre-stop spool, once what it holds has gone out. Policy/low-storage
        // pauses keep the stream so a transient pause resumes the same recording.
        prv_end_stream_after_flush_locked(AudioCompanionStopReasonUserDisabled);
        prv_stop_capture_locked();
      }
      prv_reevaluate_locked();
      break;
    case AudioCompanionCtrlMsgIdResumeRequest:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      prv_send_ack_locked(msg->resume_request.request_token, AudioCompanionAckStatusOk);
      if (s_receiver_pause_requested || s_receiver_flags_pause) {
        s_receiver_pause_requested = false;
        s_receiver_flags_pause = false;
        prv_reevaluate_locked();
      }
      break;
    case AudioCompanionCtrlMsgIdReceiverOptions:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      s_session.features = msg->receiver_options.features;
      s_session.max_hold_seconds = msg->receiver_options.max_hold_seconds;
      PBL_LOG_INFO("Audio receiver options: features 0x%" PRIx32 ", hold %u s", s_session.features,
                   (unsigned)s_session.max_hold_seconds);
      s_receiver_places_by_stream_time =
          (s_session.features & AUDIO_COMPANION_RECEIVER_FEATURE_STREAM_TIME) != 0;
      s_receiver_wants_second_mic =
          (s_session.features & AUDIO_COMPANION_RECEIVER_FEATURE_SECOND_MIC) != 0;
      prv_send_ack_locked(msg->receiver_options.request_token, AudioCompanionAckStatusOk);
      prv_update_spool_backing_locked();
      prv_update_hold_locked();
      prv_send_watch_stats_locked(AudioCompanionWatchStatsReasonSessionStart, true);
      prv_send_stream_time_locked(true);
      break;
    case AudioCompanionCtrlMsgIdPresenceRequest: {
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      const uint8_t mode = msg->presence_request.mode;
      if (mode > AudioCompanionPresenceModeStopChanges) {
        prv_send_ack_locked(msg->presence_request.request_token, AudioCompanionAckStatusRejected);
        break;
      }
      if (mode != AudioCompanionPresenceModeOnce) {
        s_session.presence_changes = (mode == AudioCompanionPresenceModeWithChanges);
      }
      prv_send_ack_locked(msg->presence_request.request_token, AudioCompanionAckStatusOk);
      audio_companion_presence_requested();
      break;
    }
    case AudioCompanionCtrlMsgIdReceiverHealth:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      PBL_LOG_DBG("Audio receiver health: battery %u pct, app state %u, queue %" PRIu32,
                  msg->receiver_health.battery_pct, msg->receiver_health.app_state,
                  msg->receiver_health.queue_depth_frames);
      prv_send_ack_locked(msg->receiver_health.request_token, AudioCompanionAckStatusOk);
      break;
    case AudioCompanionCtrlMsgIdEnableRequest:
      prv_handle_enable_request_locked(&msg->enable_request);
      break;
    case AudioCompanionCtrlMsgIdPhoneFocusState:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      do_not_disturb_set_phone_focus(msg->phone_focus_state.enabled != 0);
      prv_send_ack_locked(msg->phone_focus_state.request_token, AudioCompanionAckStatusOk);
      break;
    case AudioCompanionCtrlMsgIdPhoneMediaState: {
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      const uint8_t flags = msg->phone_media_state.flags;
      PBL_LOG_DBG("Phone media state: flags 0x%x", flags);
      prv_send_ack_locked(msg->phone_media_state.request_token, AudioCompanionAckStatusOk);
      if (flags & AUDIO_COMPANION_PHONE_MEDIA_CHECKED) {
        music_set_phone_audio_report(flags & AUDIO_COMPANION_PHONE_MEDIA_OTHER_AUDIO);
      }
      break;
    }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
    case AudioCompanionCtrlMsgIdDualMicTest:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      prv_send_ack_locked(
          msg->dual_mic_test.request_token,
          dual_mic_test_handle_request(&msg->dual_mic_test, prv_dual_mic_allowed_locked()));
      break;
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MUSE
    case AudioCompanionCtrlMsgIdMuseSetupOpen:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      prv_send_ack_locked(msg->muse_setup_open.request_token,
                          audio_companion_muse_handle_open(&msg->muse_setup_open));
      break;
    case AudioCompanionCtrlMsgIdMuseSetupClose:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      prv_send_ack_locked(msg->muse_setup_close.request_token,
                          audio_companion_muse_handle_close(msg->muse_setup_close.reason));
      break;
    case AudioCompanionCtrlMsgIdMuseSetupTx:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      prv_send_ack_locked(
          msg->muse_setup_tx.request_token,
          audio_companion_muse_handle_tx(msg->muse_setup_tx.data, msg->muse_setup_tx.length));
      break;
    case AudioCompanionCtrlMsgIdMuseSetupDisconnect:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      prv_send_ack_locked(
          msg->muse_setup_disconnect.request_token,
          audio_companion_muse_handle_disconnect(msg->muse_setup_disconnect.delay_ms));
      break;
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
    case AudioCompanionCtrlMsgIdAssistantUpdate: {
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      const AudioCompanionAssistantUpdate *update = &msg->assistant_update;
      if (update->kind == AudioCompanionAssistantUpdateBegin) {
        // The receiver's own turn waits while one of the wearer's questions is under way.
        const AudioCompanionAssistantPhase phase = s_assistant.phase;
        if (prv_ptt_capturing_locked() || prv_ptt_sending_locked() ||
            phase == AudioCompanionAssistantPhaseListening ||
            phase == AudioCompanionAssistantPhaseSending ||
            phase == AudioCompanionAssistantPhaseWaiting ||
            phase == AudioCompanionAssistantPhaseAnswering) {
          prv_send_ack_locked(update->request_token, AudioCompanionAckStatusBusy);
          break;
        }
        // The wearer's next question numbers itself after this turn.
        s_ptt_turn_counter = update->turn;
      }
      if (update->kind == AudioCompanionAssistantUpdateError &&
          update->detail == AudioCompanionAssistantErrorDidNotCatch &&
          update->turn == s_assistant.turn && prv_assistant_restore_before_locked(update->detail)) {
        // No words in it: the question never happened, and the conversation is shown again with
        // a word about it.
        prv_ptt_set_fast_link_locked(false);
        prv_send_ack_locked(update->request_token, AudioCompanionAckStatusOk);
        break;
      }
      assistant_view_apply(&s_assistant, update->turn, update->kind, update->detail, update->text,
                           update->length);
      if (update->turn == s_assistant.turn) {
        if (update->kind == AudioCompanionAssistantUpdateBegin) {
          s_assistant.began_at = pbl_realtime();
        }
        if (update->kind == AudioCompanionAssistantUpdateDone ||
            update->kind == AudioCompanionAssistantUpdateError) {
          prv_ptt_set_fast_link_locked(false);
          prv_assistant_drop_before_locked();
          prv_assistant_maybe_notify_locked();
        } else {
          // Still talking about it: the link stays quick, and the quiet limit starts over.
          prv_ptt_start_fast_link_locked();
        }
      }
      prv_send_ack_locked(update->request_token, AudioCompanionAckStatusOk);
      break;
    }
    case AudioCompanionCtrlMsgIdWatchAction:
      if (!s_session.authorized) {
        prv_send_error_locked(AudioCompanionErrorCodeUnauthorized, 0);
        break;
      }
      prv_send_ack_locked(
          msg->watch_action.request_token,
          watch_actions_handle_fragment(msg->watch_action.action_id, msg->watch_action.flags,
                                        msg->watch_action.data, msg->watch_action.length));
      break;
#endif
    default:
      break;
  }
}

// ---- bt_driver entry points (BT host task -> system task handoff) ----

typedef struct {
  size_t length;
  uint8_t data[];
} ControlWriteWork;

static void prv_control_write_system_task_cb(void *data) {
  ControlWriteWork *work = data;
  AudioCompanionControlMsg msg;
  const AudioCompanionParseResult result =
      audio_companion_protocol_parse_control(work->data, work->length, &msg);

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  switch (result) {
    case AudioCompanionParseResultOk: {
      const bool was_presumed_gone = s_receiver_presumed_gone;
      prv_note_receiver_activity_locked();
      prv_handle_control_msg_locked(&msg);
      prv_moments_post_flush_locked();
      if (was_presumed_gone) {
        // Receiver came back after the liveness watchdog tripped; resume streaming.
        prv_reevaluate_locked();
      }
      break;
    }
    case AudioCompanionParseResultMalformed:
      PBL_LOG_WRN("Audio companion: malformed control write (%u bytes)", (unsigned)work->length);
      prv_send_error_locked(AudioCompanionErrorCodeMalformed, 0);
      break;
    case AudioCompanionParseResultUnknown:
      break;
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
  pbl_free(work);
}

void audio_companion_handle_control_write(const uint8_t *data, size_t length) {
  if (!s_initialized || !data || length == 0 || length > AUDIO_COMPANION_MAX_CONTROL_WRITE_BYTES) {
    return;
  }
  ControlWriteWork *work = pbl_malloc(sizeof(ControlWriteWork) + length);
  if (!work) {
    return;
  }
  work->length = length;
  memcpy(work->data, data, length);
  pbl_sys_work_call(prv_control_write_system_task_cb, work);
}

static void prv_subscription_system_task_cb(void *data) {
  const uintptr_t packed = (uintptr_t)data;
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_session.data_subscribed = (packed & 1) != 0;
  s_session.control_subscribed = (packed & 2) != 0;
  if (!s_session.control_subscribed) {
    prv_clear_receiver_options_locked(); // the options were that subscription's
  }
  PBL_LOG_INFO("Audio companion subscriptions: data=%u control=%u",
               (unsigned)s_session.data_subscribed, (unsigned)s_session.control_subscribed);
  if (s_session.data_subscribed || s_session.control_subscribed) {
    prv_note_receiver_activity_locked(); // a (re)subscribe is proof the receiver is present
  }
  if (prv_session_ready_locked()) {
    s_offline_baseline_dropped = 0;
  }
  // Re-announce on reconnect is centralized in prv_reevaluate_locked (keyed off s_stream_attached)
  // so it fires regardless of whether the receiver subscribes before or after AUTH — iOS subscribes
  // both characteristics first, so doing it here would miss the common reconnect.
  prv_reevaluate_locked();
  prv_moments_post_flush_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

void audio_companion_handle_subscription_change(bool data_subscribed, bool control_subscribed) {
  if (!s_initialized) {
    return;
  }
  const uintptr_t packed = (data_subscribed ? 1 : 0) | (control_subscribed ? 2 : 0);
  pbl_sys_work_call(prv_subscription_system_task_cb, (void *)packed);
}

static void prv_disconnect_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  PBL_LOG_INFO("Audio companion: receiver disconnected; session reset");
  s_session.authorized = false;
  prv_clear_receiver_options_locked();
  do_not_disturb_set_phone_focus(false);
  s_session.data_subscribed = false;
  s_session.control_subscribed = false;
  memset(s_session.receiver_id, 0, sizeof(s_session.receiver_id));
  // The policy pause is the receiver's session-scoped request; clear it so the watch is never
  // stranded in PausedPolicy once the receiver is gone. The phone re-asserts pause on reconnect
  // if it still wants one (declarative reconcile on the app side).
  s_receiver_pause_requested = false;
  s_receiver_flags_pause = false;
  s_receiver_presumed_gone = false;
  if (s_consent.pending) {
    s_consent.pending = false;
    pbl_delayed_work_cancel(&s_consent_timer);
    memset(&s_consent, 0, sizeof(s_consent));
  }
  prv_note_receiver_gone_locked();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  prv_ptt_receiver_gone_locked();
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
  dual_mic_test_link_lost();
#endif
  prv_reevaluate_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  watch_actions_receiver_gone();
#endif
}

void audio_companion_handle_disconnect(void) {
  if (!s_initialized) {
    return;
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MUSE
  audio_companion_muse_receiver_gone();
#endif
  pbl_sys_work_call(prv_disconnect_system_task_cb, NULL);
}

//! major.minor.patch as the phone's fixtures spell it: (major << 24) | (minor << 16) | patch.
static uint32_t prv_fw_version_packed(void) {
  unsigned int major = 0;
  unsigned int minor = 0;
  const char *patch_str = NULL;
  version_get_major_minor_patch(&major, &minor, &patch_str);
  unsigned int patch = 0;
  for (const char *c = patch_str; c && *c >= '0' && *c <= '9'; c++) {
    patch = patch * 10 + (unsigned int)(*c - '0');
  }
  return ((major & 0xFF) << 24) | ((minor & 0xFF) << 16) | (patch & 0xFFFF);
}

void audio_companion_fill_info(uint8_t *buf, size_t *length_in_out) {
  if (!buf || !length_in_out) {
    return;
  }
  if (pbl_mutex_lock(&s_lock, PBL_MSEC(INFO_READ_LOCK_TIMEOUT_MS)) != 0) {
    *length_in_out = 0;
    PBL_LOG_WRN("Audio companion info read: service busy");
    return;
  }
  uint8_t flags = AUDIO_COMPANION_INFO_FLAG_BACKPRESSURE_COUNTER;
  if (audio_companion_auth_receiver_exists()) {
    flags |= AUDIO_COMPANION_INFO_FLAG_RECEIVER_BOUND;
  }
  if (s_enabled) {
    flags |= AUDIO_COMPANION_INFO_FLAG_ENABLED;
  }
  if (s_consent.pending) {
    flags |= AUDIO_COMPANION_INFO_FLAG_CONSENT_PENDING;
  }
  const AudioCompanionRebootTraceEntry *newest =
      audio_companion_reboot_trace_newest(&s_reboot_trace);
  uint32_t capabilities =
      AUDIO_COMPANION_CAPABILITY_DURABLE_MOMENTS | AUDIO_COMPANION_CAPABILITY_PHONE_FOCUS |
      AUDIO_COMPANION_CAPABILITY_RECEIVER_OPTIONS | AUDIO_COMPANION_CAPABILITY_PRESENCE;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MUSE
  capabilities |= AUDIO_COMPANION_CAPABILITY_MUSE_SETUP;
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  capabilities |= AUDIO_COMPANION_CAPABILITY_PUSH_TO_TALK |
                  AUDIO_COMPANION_CAPABILITY_WATCH_ACTIONS |
                  AUDIO_COMPANION_CAPABILITY_ANSWER_RESTART | AUDIO_COMPANION_CAPABILITY_FOLLOW_UP |
                  AUDIO_COMPANION_CAPABILITY_CONVERSATION;
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
  capabilities |= AUDIO_COMPANION_CAPABILITY_DUAL_MIC_TEST;
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
  capabilities |= AUDIO_COMPANION_CAPABILITY_SECOND_MIC;
#endif
  const AudioCompanionInfo info = {
    .info_version = 2,
    .watch_capabilities = capabilities,
    .protocol_min = AUDIO_COMPANION_PROTOCOL_VERSION,
    .protocol_max = AUDIO_COMPANION_PROTOCOL_VERSION,
    .service_state = (uint8_t)s_state,
    .codec_bitmap = 0x01, // Speex wideband
    .flags = flags,
    .fw_version_packed = prv_fw_version_packed(),
    .send_backpressure_events = s_send_backpressure_events,
    .last_reboot_reason = newest ? newest->reason_code : 0,
    .fault_boots = s_reboot_trace.consecutive_fault_boots,
    .error_reboots = (uint8_t)PBL_MIN(s_reboot_trace.total_error_reboots, UINT8_MAX),
    .stood_down = s_stood_down_at_boot ? 1 : 0,
    .fault_pc = newest ? newest->fault_pc : 0,
    .fault_lr = newest ? newest->fault_lr : 0,
  };
  *length_in_out = audio_companion_protocol_build_info(buf, *length_in_out, &info);
  pbl_mutex_unlock(&s_lock);
  // Debug, not info: the phone re-reads Info every 20 s for as long as the watch is suppressing
  // silence, and an INFO line is a flash write each time -- thousands a day for a fact the
  // phone's own log already records.
  PBL_LOG_DBG("Audio companion info read (state=%u flags=0x%02x)", info.service_state, info.flags);
}

// ---- Mic arbitration ----
//
// Recording is mic_manager's background client: dictation and foreground apps take the mic from
// it, a question holds it like any foreground owner, and the manager says when it is free again.

void audio_companion_mic_conflict_begin(void) {
  if (!s_initialized) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_owns_mic) {
    prv_record_silence_gap_locked();
    prv_begin_gap_pause_locked(AudioCompanionGapReasonMicConflict);
    s_mic_conflicts++;
  }
  prv_stop_capture_locked();
  s_mic_conflict_active = true;
  prv_reevaluate_locked();
  pbl_mutex_unlock(&s_lock);
  // Synchronous, so the conflict is settled before whoever took the mic carries on
  prv_apply_pending();
}

void audio_companion_mic_conflict_end(void) {
  if (!s_initialized) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_mic_conflict_active = false;
  prv_reevaluate_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

//! The manager took the mic, on the taking task with the manager unlocked and the driver already
//! stopped. The pause is a mic-conflict gap until prv_mic_free_cb() says the mic is free.
static void prv_mic_preempted(void *context) {
  pbl_mutex_lock(&s_capture_lock, PBL_FOREVER);
  prv_note_mic_stopped();
  pbl_mutex_unlock(&s_capture_lock);
  audio_companion_mic_conflict_begin();
}

static void prv_mic_free_system_task_cb(void *data) {
  audio_companion_mic_conflict_end();
}

//! Runs on the task that freed the mic, possibly under that client's locks, so it only posts.
static void prv_mic_free_cb(void *context) {
  pbl_sys_work_call(prv_mic_free_system_task_cb, NULL);
}

// ---- Battery policy ----

static void prv_battery_state_changed(void *data, void *context) {
  const BatteryChargeState charge = battery_get_charge_state();
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  bool low = s_low_battery;
  if (charge.charge_percent < CONFIG_AUDIO_COMPANION_LOW_BATTERY_PERCENT) {
    low = true;
  } else if (charge.charge_percent >=
             CONFIG_AUDIO_COMPANION_LOW_BATTERY_PERCENT + LOW_BATTERY_RESUME_HYSTERESIS_PCT) {
    low = false;
  }
  if (low != s_low_battery) {
    s_low_battery = low;
    prv_reevaluate_locked();
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  // Also collect offline, before the first presence request, on an existing battery update.
  pbl_sys_work_call(audio_companion_power_poll, NULL);
#endif
}

// ---- Task watchdog channel map ----

//! Long enough after boot for every task watchdog channel to be registered (KernelMain's is the
//! last, at the end of main()'s init).
#define WDT_CHANNEL_MAP_SAVE_DELAY_MS (60 * 1000)

static struct pbl_delayed_work s_wdt_channel_map_timer =
    PBL_DELAYED_WORK_INITIALIZER(prv_wdt_channel_map_timer_cb);

static void prv_save_wdt_channel_map_system_task_cb(void *unused) {
  uint8_t map[AUDIO_COMPANION_WDT_CHANNELS];
  for (int ch = 0; ch < AUDIO_COMPANION_WDT_CHANNELS; ch++) {
    struct pbl_thread *thread = pbl_task_wdt_get_thread(ch);
    const PebbleTask task = thread ? pebble_task_get_task_for_thread(thread) : PebbleTask_Unknown;
    map[ch] = (task < NumPebbleTask) ? (uint8_t)task : AUDIO_COMPANION_WDT_CHANNEL_NONE;
  }
  audio_companion_wdt_channel_map_save(map);
}

static void prv_wdt_channel_map_timer_cb(struct pbl_work *work) {
  prv_save_wdt_channel_map_system_task_cb(NULL);
}

//! Save this boot's channel map for the next boot to read a watchdog reset through.
static void prv_schedule_wdt_channel_map_save(void) {
  pbl_delayed_work_reschedule(&pbl_sys_workq, &s_wdt_channel_map_timer,
                              PBL_MSEC(WDT_CHANNEL_MAP_SAVE_DELAY_MS));
}

// ---- Public API ----

//! Record why the previous session ended into the persisted reboot ring, so a user who notices
//! the watch restarted can read the fault class from Settings. The OS captured the reason in a
//! battery-backed register at boot; we just persist it alongside whether background audio was on.
//! Does its own flash I/O, so it must run without the service lock held.
static void prv_record_boot_reboot_trace(void) {
  RebootReason full;
  reboot_reason_get_last_reboot_reason_full(&full);
  uint8_t reason = (uint8_t)reboot_reason_get_last_reboot_reason();
  const bool enabled = shell_prefs_get_audio_companion_enabled();

  // A hang the task watchdog cannot see (interrupts locked, or a spin it cannot preempt) is reset
  // by the hardware watchdog with no reason recorded. Without this it would read as a benign
  // "unknown" restart, and the fault-loop stand-down would never count it.
  if (reason == RebootReasonCode_Watchdog && full.code == RebootReasonCode_Unknown) {
    reason = AUDIO_COMPANION_REBOOT_REASON_HW_WATCHDOG;
  }

  // Carry the OS's stuck-task evidence into the persisted ring. Without this the trace can only
  // say "watchdog", which is the fault class, not the culprit; with it the watch can name the
  // task that stalled and hand over a PC/LR to symbolize against the firmware ELF.
  AudioCompanionRebootTraceDetail detail = {0};
  if (reason == RebootReasonCode_Watchdog) {
    // The task watchdog records channel masks (fed, active); read them through the channel map
    // of the boot that reset, which that boot saved.
    uint8_t channel_tasks[AUDIO_COMPANION_WDT_CHANNELS];
    audio_companion_wdt_channel_map_load(channel_tasks);
    audio_companion_reboot_trace_tasks_from_channels(full.data8[0], full.data8[1], channel_tasks,
                                                     &detail.watchdog_bits, &detail.watchdog_mask);
    detail.fault_pc = full.watchdog.stuck_task_pc;
    detail.fault_lr = full.watchdog.stuck_task_lr;
    detail.fault_extra = full.watchdog.stuck_task_callback;
  } else if (reason == RebootReasonCode_EventQueueFull) {
    detail.fault_pc = full.event_queue.push_lr;
    detail.fault_lr = full.event_queue.current_event;
    detail.fault_extra = full.event_queue.dropped_event;
  } else if (reason == RebootReasonCode_OutOfMemory) {
    detail.fault_pc = full.heap_data.heap_alloc_lr;
    detail.fault_lr = full.heap_data.heap_ptr;
  } else if (audio_companion_reboot_trace_is_error_reason(reason)) {
    detail.fault_pc = full.extra.value;
  }

  AudioCompanionRebootTrace trace;
  audio_companion_reboot_trace_load(&trace);
  audio_companion_reboot_trace_record(&trace, reason, enabled, (uint32_t)pbl_realtime(), &detail);

  // Fail closed on a crash run. The bootloader escalates to recovery firmware when the watch keeps
  // restarting before it stabilizes, which costs the user a reflash to get their watch back --
  // a background feature must not be able to cause that. Stand down and say so instead; the user
  // re-enables when they choose to.
  const bool stand_down =
      enabled && trace.consecutive_fault_boots >= AUDIO_COMPANION_FAULT_LOOP_THRESHOLD;
  if (stand_down) {
    // Clear the run so re-enabling gets a fresh start rather than tripping again next boot.
    trace.consecutive_fault_boots = 0;
    PBL_LOG_WRN(
        "Audio companion: %u restarts without a healthy session; disabling background "
        "audio so the watch does not fall back to recovery",
        (unsigned)AUDIO_COMPANION_FAULT_LOOP_THRESHOLD);
    shell_prefs_set_audio_companion_enabled(false);
  }

  audio_companion_reboot_trace_save(&trace);

  const bool restarted_on_fault = audio_companion_reboot_trace_is_error_reason(reason);
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_reboot_trace = trace;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL
  s_spool_ram_from_s = restarted_on_fault ? SPOOL_RAM_AFTER_FAULT_S : 0;
#endif
  pbl_mutex_unlock(&s_lock);

  if (stand_down) {
    s_stood_down_at_boot = true;
    audio_companion_apply_enabled(false);
    prv_post_stand_down_alert();
  }

  if (restarted_on_fault) {
    const AudioCompanionRebootTraceEntry *newest = audio_companion_reboot_trace_newest(&trace);
    const char *stuck = audio_companion_reboot_trace_stuck_task_name(newest);
    // Hashed logging allows at most two %s per line, so fold the missing-task case into one.
    PBL_LOG_WRN(
        "Audio companion: previous restart was a fault (%s, stuck task %s); "
        "%u faults / %u boots logged",
        audio_companion_reboot_trace_reason_name(reason), stuck ? stuck : "n/a",
        (unsigned)trace.total_error_reboots, (unsigned)trace.total_reboots);
    PBL_LOG_WRN("Audio companion: fault detail pc=0x%08" PRIx32 " lr=0x%08" PRIx32
                " extra=0x%08" PRIx32 " (audio %s)",
                detail.fault_pc, detail.fault_lr, detail.fault_extra,
                enabled ? "enabled" : "disabled");
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL
    PBL_LOG_INFO("Audio companion: spool on the heap for the first %u s after a fault restart",
                 (unsigned)SPOOL_RAM_AFTER_FAULT_S);
#endif
  } else {
    PBL_LOG_INFO("Audio companion: previous restart reason: %s",
                 audio_companion_reboot_trace_reason_name(reason));
  }

  // After the trace: a fault restart since the trial was switched on is what switches it off.
  audio_companion_memory_trial_boot(trace.total_error_reboots, restarted_on_fault);
}

void audio_companion_init(void) {
  audio_companion_spool_init();
  audio_companion_auth_init();
  mic_manager_set_background_free_cb(prv_mic_free_cb, NULL);

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  StoredMomentQueue moments;
  if (audio_companion_auth_load_marks(&moments, sizeof(moments)) && moments.version == 1 &&
      moments.count <= MOMENTS_MAX_QUEUED) {
    s_moments_count = moments.count;
    s_moment_counter = moments.counter;
    memcpy(s_moments, moments.marks, sizeof(s_moments));
  }
  audio_companion_reboot_trace_clear(&s_reboot_trace);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MUSE
  audio_companion_muse_init();
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  watch_actions_init();
#endif
  s_initialized = true;
  s_enabled = shell_prefs_get_audio_companion_enabled();
  s_pause_stationary_enabled = shell_prefs_get_audio_companion_pause_stationary_enabled();
  s_pause_low_power_enabled = shell_prefs_get_audio_companion_pause_low_power_enabled();
  s_silence_mode = (AudioCompanionSilenceMode)shell_prefs_get_audio_companion_silence_mode();
  const BatteryChargeState charge = battery_get_charge_state();
  s_low_battery = charge.charge_percent < CONFIG_AUDIO_COMPANION_LOW_BATTERY_PERCENT;
  prv_reevaluate_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();

  pbl_wire_subscribe(&s_battery_subscriber);
}

void audio_companion_handle_prefs_loaded(void) {
  // The settings live in the shell prefs file, which shell_prefs_init() loads only after this
  // service has already initialized at boot. So audio_companion_init() above necessarily reads
  // compile-time defaults. Re-read the settings here, once the prefs are actually loaded, so a
  // reboot (which connection resets can trigger) restores the user's choices instead of defaults.
  if (!s_initialized) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_enabled = shell_prefs_get_audio_companion_enabled();
  s_pause_stationary_enabled = shell_prefs_get_audio_companion_pause_stationary_enabled();
  s_pause_low_power_enabled = shell_prefs_get_audio_companion_pause_low_power_enabled();
  s_silence_mode = (AudioCompanionSilenceMode)shell_prefs_get_audio_companion_silence_mode();
  prv_reevaluate_locked();
  const bool record_reboot = !s_reboot_trace_recorded;
  s_reboot_trace_recorded = true;
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();

  // Now that the persisted prefs are loaded (so the "enabled" flag is accurate) capture the
  // previous reboot reason into the flight recorder. Done once per boot, outside the lock. It
  // reads the previous boot's watchdog channel map, so this boot's is saved only afterwards.
  if (record_reboot) {
    prv_record_boot_reboot_trace();
    prv_schedule_wdt_channel_map_save();
  }
}

void audio_companion_get_reboot_trace(struct AudioCompanionRebootTrace *out) {
  if (!out) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  *out = s_reboot_trace;
  pbl_mutex_unlock(&s_lock);
}

bool audio_companion_is_enabled(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool enabled = s_enabled;
  pbl_mutex_unlock(&s_lock);
  return enabled;
}

bool audio_companion_receiver_authorized(void) {
  // No s_lock: PPoGATT asks with bt_lock held. Plain bool reads; the worst case is a stale answer.
  return s_initialized && s_session.authorized && !s_receiver_presumed_gone;
}

bool audio_companion_keeps_bluetooth_enabled(RunLevel runlevel) {
  if (runlevel != RunLevel_Stationary) {
    return false;
  }
  return audio_companion_is_enabled() && audio_companion_auth_receiver_exists();
}

void audio_companion_apply_enabled(bool enabled) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_enabled != enabled) {
    s_enabled = enabled;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
    if (!enabled) {
      dual_mic_test_erase();
    }
#endif
    prv_reevaluate_locked();
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

void audio_companion_set_enabled(bool enabled) {
  shell_prefs_set_audio_companion_enabled(enabled);
  audio_companion_apply_enabled(enabled);
}

void audio_companion_set_runlevel(RunLevel runlevel) {
  if (!s_initialized) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_runlevel != runlevel) {
    s_runlevel = runlevel;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
    if (runlevel != RunLevel_Normal && runlevel != RunLevel_Stationary) {
      dual_mic_test_erase();
    }
#endif
    // The stillness clock the verdict's bar relaxes on. Uptime is whole seconds, so a boot-time
    // entry is nudged off zero, which means "not stationary".
    s_stationary_since_ms = (runlevel == RunLevel_Stationary) ? PBL_MAX(prv_uptime_ms(), 1u) : 0;
    memset(&s_stationary_latch, 0, sizeof(s_stationary_latch));
    // Entering or leaving Stationary decides the mute and owns the listen cadence.
    prv_update_stationary_mute_locked();
    prv_reevaluate_locked();
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

bool audio_companion_get_pause_stationary_enabled(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool enabled = s_pause_stationary_enabled;
  pbl_mutex_unlock(&s_lock);
  return enabled;
}

void audio_companion_set_pause_stationary_enabled(bool enabled) {
  shell_prefs_set_audio_companion_pause_stationary_enabled(enabled);
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_pause_stationary_enabled != enabled) {
    s_pause_stationary_enabled = enabled;
    prv_reevaluate_locked();
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

bool audio_companion_get_pause_low_power_enabled(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool enabled = s_pause_low_power_enabled;
  pbl_mutex_unlock(&s_lock);
  return enabled;
}

void audio_companion_set_pause_low_power_enabled(bool enabled) {
  shell_prefs_set_audio_companion_pause_low_power_enabled(enabled);
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_pause_low_power_enabled != enabled) {
    s_pause_low_power_enabled = enabled;
    prv_reevaluate_locked();
  }
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

bool audio_companion_get_silence_suppression_enabled(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool enabled = s_silence_mode != AudioCompanionSilenceModeOff;
  pbl_mutex_unlock(&s_lock);
  return enabled;
}

void audio_companion_set_silence_suppression_enabled(bool enabled) {
  shell_prefs_set_audio_companion_silence_suppression_enabled(enabled);
  audio_companion_set_silence_mode(enabled ? AudioCompanionSilenceModeLight
                                           : AudioCompanionSilenceModeOff);
}

AudioCompanionSilenceMode audio_companion_get_silence_mode(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const AudioCompanionSilenceMode mode = s_silence_mode;
  pbl_mutex_unlock(&s_lock);
  return mode;
}

void audio_companion_set_silence_mode(AudioCompanionSilenceMode mode) {
  if (mode >= AudioCompanionSilenceModeCount) {
    return;
  }
  shell_prefs_set_audio_companion_silence_mode((uint8_t)mode);
  shell_prefs_set_audio_companion_silence_suppression_enabled(mode != AudioCompanionSilenceModeOff);
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_silence_mode != mode) {
    // BUG: this used to end the run only when switching TO Off, so Light -> Aggressive left a
    // suppression run and a half-full trailing window in place while the rule under them changed
    // — the window's frame count and quiet population now mean something different, and the head
    // index can be past the end of the new window. Any mode change ends the run and re-arms from
    // scratch, which is also the honest reading: the user changed the rule, so the old verdict
    // stops applying.
    prv_record_silence_gap_locked();
    // ...and the trailing window with it. Its frame count and quiet population were collected
    // against the old mode's threshold and length; read under the new one they mean something
    // else, and a shorter window would leave the ring head past its own end.
    prv_silence_window_reset_locked();
    if (prv_session_ready_locked()) {
      prv_start_drain_timer_locked();
    }
    s_silence_mode = mode;
  }
  pbl_mutex_unlock(&s_lock);
}

AudioCompanionServiceState audio_companion_get_state(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const AudioCompanionServiceState state = s_state;
  pbl_mutex_unlock(&s_lock);
  return state;
}

void audio_companion_get_diagnostics(AudioCompanionDiagnostics *diag_out) {
  if (!diag_out) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  AudioCompanionSpoolStats stats;
  audio_companion_spool_get_stats(&stats);
  const SilenceModeConfig *silence_config = prv_silence_mode_config(s_silence_mode);
  *diag_out = (AudioCompanionDiagnostics){
    .state = s_state,
    .captured_frames = s_captured_frames,
    .sent_frames = s_sent_frames,
    .send_backpressure_events = s_send_backpressure_events,
    .gap_records = stats.gap_records,
    .dropped_overflow_frames = stats.dropped_overflow_frames,
    .mic_conflicts = s_mic_conflicts,
    .suppressed_silence_frames = s_suppressed_silence_frames,
    .silence_runs = s_silence_runs,
    .silence_level = s_silence_last_level,
    .silence_enter_threshold = silence_config ? silence_config->quiet_threshold : 0,
    .silence_resume_threshold = silence_config ? silence_config->resume_threshold : 0,
    .silence_raw_level = s_silence_last_raw_level,
    .silence_quiet_permille = prv_silence_window_permille_locked(),
    .silence_suppressing = s_silence_suppressing,
    .spool_bytes = stats.current_bytes,
    .spool_high_water_bytes = stats.high_water_bytes,
    .spool_capacity_bytes = stats.capacity_bytes,
    .spool_check_failures = stats.check_failures,
    .spool_external = stats.external,
    .loss_alerts_posted = s_loss_alerts_posted,
    .kernel_heap_free_bytes = audio_companion_spool_heap_free_bytes(),
    .mic_on_seconds =
        (s_mic_on_ms_total + (s_mic_on_since_ms ? (prv_uptime_ms() - s_mic_on_since_ms) : 0)) /
        1000,
    .uptime_seconds = time_get_uptime_seconds(),
    .runlevel = s_runlevel,
  };
  pbl_mutex_unlock(&s_lock);
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MUSE
bool audio_companion_relay_notify_control(const uint8_t *data, size_t length) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool sent = s_session.authorized && s_session.control_subscribed &&
                    pbl_bt_audio_companion_notify_control(data, length);
  pbl_mutex_unlock(&s_lock);
  return sent;
}
#endif

// ---- Marked moments (PROTOCOL.md 4.6) ----

static bool prv_moments_persist_locked(void) {
  StoredMomentQueue queue = {.version = 1, .count = s_moments_count, .counter = s_moment_counter};
  memcpy(queue.marks, s_moments, sizeof(s_moments));
  return audio_companion_auth_save_marks(&queue, sizeof(queue));
}

static void prv_moments_saved_locked(const AudioCompanionMomentSavedMsg *msg) {
  for (uint8_t i = 0; i < s_moments_count; i++) {
    if (s_moments[i].mark_id != msg->mark_id || s_moments[i].wall_ms != msg->wall_ms) {
      continue;
    }
    const AudioCompanionMomentMarkMsg removed = s_moments[i];
    memmove(&s_moments[i], &s_moments[i + 1], sizeof(s_moments[0]) * (s_moments_count - i - 1));
    s_moments_count--;
    if (!prv_moments_persist_locked()) {
      memmove(&s_moments[i + 1], &s_moments[i], sizeof(s_moments[0]) * (s_moments_count - i));
      s_moments[i] = removed;
      s_moments_count++;
      prv_send_ack_locked(msg->request_token, AudioCompanionAckStatusBusy);
      return;
    }
    break;
  }
  prv_send_ack_locked(msg->request_token, AudioCompanionAckStatusOk);
}

//! Bluetooth acceptance is not a durable receipt. Retry until the phone confirms its commit.
static void prv_moments_flush_system_task_cb(void *data) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_moments_flush_posted = false;
  uint8_t sent = 0;
  while (sent < s_moments_count && s_session.authorized && s_session.control_subscribed) {
    if (!pbl_bt_audio_companion_notify_control((const uint8_t *)&s_moments[sent],
                                               sizeof(s_moments[sent]))) {
      break;
    }
    PBL_LOG_DBG("Moment %u sent", s_moments[sent].mark_id);
    sent++;
  }
  s_moments_sent = sent > 0;
  s_moments_last_sent_ms = prv_uptime_ms();
  pbl_mutex_unlock(&s_lock);
}

static void prv_moments_post_flush_locked(void) {
  if (s_moments_count == 0 || s_moments_flush_posted || !s_session.authorized ||
      !s_session.control_subscribed ||
      (s_moments_sent && prv_uptime_ms() - s_moments_last_sent_ms < 30000)) {
    return;
  }
  s_moments_flush_posted = true;
  pbl_sys_work_call(prv_moments_flush_system_task_cb, NULL);
}

AudioCompanionMarkResult audio_companion_mark_moment(void) {
  if (!s_initialized) {
    return AudioCompanionMarkNoReceiver;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (!audio_companion_auth_receiver_exists()) {
    pbl_mutex_unlock(&s_lock);
    return AudioCompanionMarkNoReceiver;
  }
  const bool recording = s_owns_mic && s_record_capture && s_stream_active;
  if (s_moments_count == MOMENTS_MAX_QUEUED) {
    pbl_mutex_unlock(&s_lock);
    return AudioCompanionMarkQueueFull;
  }
  const uint8_t old_counter = s_moment_counter;
  s_moment_counter = (uint8_t)(s_moment_counter + 1) ? (uint8_t)(s_moment_counter + 1) : 1;
  audio_companion_protocol_build_moment_mark(
      (uint8_t *)&s_moments[s_moments_count++], sizeof(s_moments[0]), s_moment_counter,
      recording ? AUDIO_COMPANION_MOMENT_FLAG_RECORDING : 0, recording ? s_stream_id : 0,
      recording ? s_next_sample_index : 0, prv_wall_clock_ms());
  if (!prv_moments_persist_locked()) {
    s_moments_count--;
    s_moment_counter = old_counter;
    pbl_mutex_unlock(&s_lock);
    return AudioCompanionMarkSaveFailed;
  }
  s_moments_sent = false;
  PBL_LOG_DBG("Moment %u saved%s", s_moment_counter, recording ? "" : " (not recording)");
  prv_moments_post_flush_locked();
  pbl_mutex_unlock(&s_lock);
  return recording ? AudioCompanionMarkRecorded : AudioCompanionMarkNotRecording;
}

bool audio_companion_query_phone_media(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  // A receiver presumed gone is often just a suspended iOS app, and a control notification is
  // what wakes one; if it really is gone, no answer comes and the caller falls back.
  const bool reachable = s_session.authorized && s_session.control_subscribed;
  if (reachable) {
    uint8_t buf[sizeof(AudioCompanionPhoneMediaQueryMsg)];
    const size_t len = audio_companion_protocol_build_phone_media_query(buf, sizeof(buf));
    prv_notify_control_locked(buf, len);
  }
  pbl_mutex_unlock(&s_lock);
  return reachable;
}

bool audio_companion_get_receiver_name(char *buf, size_t buf_size) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool result = audio_companion_auth_get_receiver_name(buf, buf_size);
  pbl_mutex_unlock(&s_lock);
  return result;
}

void audio_companion_forget_receiver(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  audio_companion_auth_forget_receiver();
  s_moments_count = 0;
  s_receiver_places_by_stream_time = false; // the next receiver speaks for itself
  s_receiver_wants_second_mic = false;
  prv_end_stream_locked(AudioCompanionStopReasonPolicy);
  if (s_session.authorized) {
    s_session.authorized = false;
    prv_clear_receiver_options_locked();
    do_not_disturb_set_phone_focus(false);
    prv_send_revoked_locked(AudioCompanionRevokedReasonUserOnWatch);
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MUSE
    audio_companion_muse_receiver_gone();
#endif
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
    prv_ptt_receiver_gone_locked();
    watch_actions_receiver_gone();
#endif
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST
  dual_mic_test_erase();
#endif
  memset(s_session.receiver_id, 0, sizeof(s_session.receiver_id));
  prv_reevaluate_locked();
  pbl_mutex_unlock(&s_lock);
  prv_apply_pending();
}

#ifdef UNITTEST
//! Lets the mic fakes assert that the driver is never entered while the service lock is held.
//! That ordering is the deadlock: the driver calls prv_mic_data_handler() under its own mutex,
//! and the handler takes s_lock.
struct pbl_mutex *audio_companion_test_get_lock(void) {
  return &s_lock;
}

//! Re-arm the once-per-boot reboot-trace capture so a test can simulate consecutive boots.
void audio_companion_test_force_reboot_trace_capture(void) {
  s_reboot_trace_recorded = false;
}

//! The suppressed-silence receiver probe's timer, so a test can fire it deterministically.
struct pbl_delayed_work *audio_companion_test_get_silence_probe_timer(void) {
  return &s_silence_probe_timer;
}

//! Whether the next drain will lead with STREAM_START for the attached session. A fresh
//! receiver session must never be handed a frame or a gap record before that announcement.
bool audio_companion_test_stream_reannounce_pending(void) {
  return s_need_stream_start;
}

bool audio_companion_test_drain_timer_running(void) {
  return s_drain_timer_running;
}

struct pbl_delayed_work *audio_companion_test_get_drain_timer(void) {
  return &s_drain_timer;
}

struct pbl_delayed_work *audio_companion_test_get_hold_timer(void) {
  return &s_hold_timer;
}

struct pbl_delayed_work *audio_companion_test_get_catch_up_timer(void) {
  return &s_catch_up_timer;
}

struct pbl_delayed_work *audio_companion_test_get_power_save_listen_timer(void) {
  return &s_power_save_listen_timer;
}

struct pbl_delayed_work *audio_companion_test_get_capture_retry_timer(void) {
  return &s_capture_retry_timer;
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
//! The quiet limit on an asked question (and the fast link it holds), so a test can run it out.
struct pbl_delayed_work *audio_companion_test_get_ptt_quiet_timer(void) {
  return &s_ptt_fast_link_timer;
}
#endif

void audio_companion_test_reset(void) {
  prv_release_second_mic();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
  s_second_mic_failed = false;
  s_second_mic_frames = 0;
#endif
  s_holds_speex_ref = false;
  audio_companion_spool_reset();
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_EXTRAM_SPOOL
  if (s_spool_holds_ram) {
    audio_companion_spool_set_external_region(NULL, 0);
    pbl_ram_put(EXTRAM);
  }
  s_spool_holds_ram = false;
  s_spool_ram_retry_s = 0;
  s_spool_ram_from_s = UINT32_MAX;
#endif
  s_receiver_gone_count = 0;
  s_stats_last_sent_s = 0;
  s_stream_time_last_sent_s = 0;
  s_receiver_places_by_stream_time = false;
  s_receiver_wants_second_mic = false;
  s_pause_flush_until_s = 0;
  s_stream_end_reason = 0;
  s_receiver_flags_pause = false;
  s_burst_heard = false;
  s_burst_post_pending = false;
  s_hold_armed_s = 0;
  s_any_sent = false;
  s_highest_sent_sequence = 0;
  s_bursting = false;
  s_burst_started_ms = 0;
  s_hold_started_s = 0;
  s_bursts = 0;
  s_longest_burst_ms = 0;
  s_longest_hold_s = 0;
  pbl_delayed_work_cancel(&s_hold_timer);
  pbl_mutex_init(&s_lock);
  pbl_mutex_init(&s_capture_lock);
  pbl_mutex_init(&s_drain_post_lock);
  s_initialized = false;
  s_state = AudioCompanionServiceStateDisabled;
  s_enabled = false;
  memset(&s_session, 0, sizeof(s_session));
  memset(&s_consent, 0, sizeof(s_consent));
  memset(&s_enable_request, 0, sizeof(s_enable_request));
  s_moments_count = 0;
  s_moment_counter = 0;
  s_moments_flush_posted = false;
  s_moments_sent = false;
  s_moments_last_sent_ms = 0;
  s_consent_handler = NULL;
  s_enable_handler = NULL;
  pbl_delayed_work_cancel(&s_consent_timer);
  pbl_delayed_work_cancel(&s_enable_timer);
  pbl_delayed_work_cancel(&s_wdt_channel_map_timer);
  s_owns_mic = false;
  s_capture_wanted = false;
  s_record_capture = false;
  s_mic_started = false;
  s_mic_held = false;
  s_mic_on_ms_total = 0;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT
  memset(&s_ptt, 0, sizeof(s_ptt));
  s_ptt_turn_counter = 0;
  prv_ptt_queue_reset_locked();
  pbl_delayed_work_cancel(&s_ptt_retry_timer);
  pbl_delayed_work_cancel(&s_ptt_fast_link_timer);
  memset(&s_assistant, 0, sizeof(s_assistant));
  pbl_free(s_assistant_before);
  s_assistant_before = NULL;
  s_ptt_quiet_backstop = false;
  s_assistant_screen_open = false;
  s_assistant_notifier = NULL;
  s_assistant_notified_count = 0;
  watch_actions_test_reset();
#endif
  s_mic_on_since_ms = 0;
  s_response_state_desired = PBL_BT_RESPONSE_TIME_MAX;
  s_response_period_desired = 0;
  s_response_dirty = false;
  s_stream_active = false;
  s_need_stream_start = false;
  s_stream_resumed = false;
  s_stream_attached = false;
  s_stream_id = 0;
  s_next_sequence = 0;
  s_next_sample_index = 0;
  s_drain_timer_running = false;
  pbl_delayed_work_cancel(&s_drain_timer);
  pbl_delayed_work_cancel(&s_catch_up_timer);
  s_catch_up_burst = false;
  s_drain_burst_cap = DRAIN_MAX_BATCHES_PER_CALL;
  s_drain_cb_pending = false;
  s_capture_parked = false;
  s_last_frame_end_ticks = 0;
  s_busy_lost_samples = 0;
  s_busy_gap_at_s = 0;
  s_pending_resume_gap_reason = 0;
  s_last_receiver_activity_ms = 0;
  s_offline_since_ms = 0;
  s_receiver_presumed_gone = false;
  pbl_delayed_work_cancel(&s_silence_probe_timer);
  s_silence_probe_outstanding = false;
  // These four leaked between test cases: a mute or a pending retry left over from the previous
  // case changed what the next one measured.
  pbl_delayed_work_cancel(&s_power_save_listen_timer);
  pbl_delayed_work_cancel(&s_capture_retry_timer);
  s_capture_retry_delay_ms = 0;
  s_stationary_muted = false;
  s_stationary_since_ms = 0;
  memset(&s_stationary_latch, 0, sizeof(s_stationary_latch));
  s_mic_conflict_active = false;
  s_receiver_pause_requested = false;
  s_low_battery = false;
  s_pause_stationary_enabled = false;
  s_pause_low_power_enabled = false;
  s_silence_mode = AudioCompanionSilenceModeOff;
  s_runlevel = RunLevel_Normal;
  s_error = false;
  s_captured_frames = 0;
  s_sent_frames = 0;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  s_work = (struct audio_companion_work){0};
#endif
  s_send_backpressure_events = 0;
  s_mic_conflicts = 0;
  s_suppressed_silence_frames = 0;
  s_silence_runs = 0;
  s_silence_last_level = 0;
  s_loss_alerts_posted = 0;
  s_alert_baseline_dropped = 0;
  s_last_alert_uptime_s = 0;
  s_offline_baseline_dropped = 0;
  s_reboot_trace_recorded = false;
  audio_companion_reboot_trace_clear(&s_reboot_trace);
  prv_reset_silence_suppression_locked();
}
#endif
