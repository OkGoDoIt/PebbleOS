/* SPDX-License-Identifier: Apache-2.0 */

#ifdef CONFIG_SERVICE_AUDIO_COMPANION

#include "audio_companion.h"

#include "window.h"

#include <inttypes.h>
#include <stdio.h>

#include <pbl/analytics/native_heartbeat_stats.h>
#include <pbl/i18n/i18n.h>
#include <pbl/kernel/assert.h>

#include <pebble/applib/app_malloc.h>
#include <pebble/applib/app_timer.h>
#include <pebble/applib/ui/status_bar_layer.h>
#include <pebble/graphics/ui/action_bar_layer.h>
#include <pebble/graphics/ui/menu_layer.h>
#include <pebble/graphics/ui/scroll_layer.h>
#include <pebble/graphics/ui/text_layer.h>
#include <pebble/process_state/app_state/app_state.h>
#include <pebble/services/audio_companion.h>
#include <pebble/services/audio_companion/memory_trial.h>
#include <pebble/services/audio_companion/reboot_trace.h>
#include <pebble/services/mic_manager.h>
#include <pebble/ui/dialogs/confirmation_dialog.h>
#include <pebble/ui/dialogs/dialog.h>
#include <pebble/ui/dialogs/expandable_dialog.h>
#include <resource/resource_ids.auto.h>

typedef enum {
  AudioCompanionSettingsToggle,
  AudioCompanionSettingsStatus,
  AudioCompanionSettingsRestarts,
  AudioCompanionSettingsSkipSilence,
  AudioCompanionSettingsReceiver,
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  AudioCompanionSettingsMemoryTrial,
  AudioCompanionSettingsMemoryCheck,
#endif
  AudioCompanionSettingsCount,
} AudioCompanionSettingsItem;

typedef struct {
  SettingsCallbacks callbacks;
  AppTimer *update_timer;
} SettingsAudioCompanionData;

#define STATUS_UPDATE_INTERVAL_MS (500)

static const char *prv_state_name(AudioCompanionServiceState state) {
  switch (state) {
    case AudioCompanionServiceStateDisabled:
      return pbl_i18n_noop("Disabled");
    case AudioCompanionServiceStateIdle:
      return pbl_i18n_noop("Idle");
    case AudioCompanionServiceStateAuthorizedIdle:
      return pbl_i18n_noop("Ready");
    case AudioCompanionServiceStateStreaming:
      return pbl_i18n_noop("Streaming");
    case AudioCompanionServiceStatePausedConflict:
      return pbl_i18n_noop("Mic in Use");
    case AudioCompanionServiceStatePausedPolicy:
      return pbl_i18n_noop("Paused");
    case AudioCompanionServiceStatePausedLowBattery:
      return pbl_i18n_noop("Low Battery");
    case AudioCompanionServiceStatePausedPowerSave:
      return pbl_i18n_noop("Power Save");
    case AudioCompanionServiceStateError:
      return pbl_i18n_noop("Error");
    default:
      return pbl_i18n_noop("Unknown");
  }
}

static void prv_forget_receiver_confirmed(ClickRecognizerRef recognizer, void *context) {
  ConfirmationDialog *dialog = context;
  const bool confirmed = (click_recognizer_get_button_id(recognizer) == BUTTON_ID_UP);
  confirmation_dialog_pop(dialog);
  if (confirmed) {
    audio_companion_forget_receiver();
    settings_menu_reload_data(SettingsMenuItemAudioCompanion);
  }
}

static void prv_forget_click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_UP, prv_forget_receiver_confirmed);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_forget_receiver_confirmed);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_forget_receiver_confirmed);
}

static void prv_show_forget_receiver_confirm(void *i18n_owner) {
  ConfirmationDialog *confirmation_dialog = confirmation_dialog_create("Forget Audio Receiver");
  Dialog *dialog = confirmation_dialog_get_dialog(confirmation_dialog);
  dialog_set_text(dialog, pbl_i18n_get("Forget the paired audio receiver?", i18n_owner));
  dialog_set_background_color(dialog, GColorRed);
  dialog_set_text_color(dialog, GColorWhite);
  dialog_set_icon(dialog, RESOURCE_ID_GENERIC_CONFIRMATION_LARGE);
  confirmation_dialog_set_click_config_provider(confirmation_dialog,
                                                prv_forget_click_config_provider);
  ActionBarLayer *action_bar = confirmation_dialog_get_action_bar(confirmation_dialog);
  action_bar_layer_set_context(action_bar, confirmation_dialog);
  app_confirmation_dialog_push(confirmation_dialog);
}

static void prv_diagnostics_close(ClickRecognizerRef recognizer, void *context) {
  expandable_dialog_pop(context);
}

#if PBL_ROUND
// What the dialog itself puts around its text.
#define DETAIL_FLOW_INSET    (8)
#define DETAIL_BOTTOM_MARGIN (10)

//! Ends the dialog's pages as far from the edge as they start, under the time: closer to it the
//! glass is too narrow for a word, which would be broken across two pages.
static void prv_detail_dialog_load(void *context) {
  ExpandableDialog *dialog = context;
  ScrollLayer *scroll = &dialog->scroll_layer;
  TextLayer *text = &dialog->dialog.text_layer;
  GRect frame = scroll->layer.frame;
  frame.size.h -= STATUS_BAR_LAYER_HEIGHT;
  layer_set_frame(&scroll->layer, &frame);

  const GRect box = text->layer.frame;
  text_layer_set_size(text, GSize(box.size.w, INT16_MAX));
  text_layer_enable_screen_text_flow_and_paging(text, DETAIL_FLOW_INSET);
  const int16_t height =
      text_layer_get_content_size(app_state_get_graphics_context(), text).h + DETAIL_BOTTOM_MARGIN;
  text_layer_set_size(text, GSize(box.size.w, height));
  scroll_layer_set_content_size(scroll, GSize(frame.size.w, box.origin.y + height));
  // Shows the action bar's arrow if there is a second page now.
  scroll->callbacks.content_offset_changed_handler(scroll, dialog);
}
#endif

static void prv_push_detail_dialog(const char *header, const char *text) {
  ExpandableDialog *dialog = expandable_dialog_create_with_params(
      "Audio Diagnostics", RESOURCE_ID_AUDIO_CASSETTE_LARGE, text, GColorBlack, GColorWhite, NULL,
      RESOURCE_ID_ACTION_BAR_ICON_CHECK, prv_diagnostics_close);
  expandable_dialog_show_action_bar(dialog, true);
#if PBL_ROUND
  dialog_show_status_bar_layer(expandable_dialog_get_dialog(dialog), true);
  const DialogCallbacks callbacks = {.load = prv_detail_dialog_load};
  dialog_set_callbacks(expandable_dialog_get_dialog(dialog), &callbacks, dialog);
#endif
  expandable_dialog_set_header(dialog, pbl_i18n_get(header, dialog));
  app_expandable_dialog_push(dialog);
}

//! The dialog copies whatever it is handed (dialog_set_text() allocates to fit) and the expandable
//! dialog scrolls, so DIALOG_MAX_MESSAGE_LEN is only a convention for callers -- these bodies get
//! room to say the whole thing rather than being cut off mid-word.
#define DETAIL_TEXT_MAX_LEN (768)

static void prv_format_duration(uint32_t seconds, char *buf, size_t buf_size);

//! Frames are a fixed 20 ms, so this is exact; it just keeps the arithmetic out of the callers.
static uint32_t prv_frames_to_seconds(uint32_t frames) {
  return (uint32_t)(((uint64_t)frames * AUDIO_COMPANION_DEFAULT_FRAME_DURATION_MS) / 1000u);
}

//! The run level, which decides both whether we may capture and -- through services_normal's
//! table -- whether data logging is allowed to upload anything at all.
static const char *prv_runlevel_name(RunLevel runlevel) {
  switch (runlevel) {
    case RunLevel_BareMinimum:
      return "bare";
    case RunLevel_FirmwareUpdate:
      return "fw update";
    case RunLevel_LowPower:
      return "low power";
    case RunLevel_Stationary:
      return "stationary";
    case RunLevel_Normal:
      return "normal";
    default:
      return "?";
  }
}

static void prv_show_diagnostics(SettingsAudioCompanionData *data) {
  AudioCompanionDiagnostics diag;
  audio_companion_get_diagnostics(&diag);

  // prv_format_duration() renders 0 as "?", which is right for "we do not know how long that boot
  // lasted" and wrong here: zero suppressed frames is a fact, and it is the fact that matters.
  char skipped[12] = "none";
  if (diag.suppressed_silence_frames > 0) {
    const uint32_t seconds = prv_frames_to_seconds(diag.suppressed_silence_frames);
    if (seconds == 0) {
      snprintf(skipped, sizeof(skipped), "<1s");
    } else {
      prv_format_duration(seconds, skipped, sizeof(skipped));
    }
  }

  // Microphone duty since boot: the number that says whether a power policy is doing anything.
  // Zero is a fact here too ("the mic has not run this boot"), not an unknown.
  char mic_on[12] = "0s";
  char uptime[12];
  if (diag.mic_on_seconds > 0) {
    prv_format_duration(diag.mic_on_seconds, mic_on, sizeof(mic_on));
  }
  prv_format_duration(diag.uptime_seconds, uptime, sizeof(uptime));

  // The analytics heartbeat behind the official Core Devices app's Battery screen. Every part of
  // that path is invisible from here -- the record goes to data logging, data logging decides when
  // to send it, the cloud decodes it -- so when that screen shows a nonsense percentage there has
  // never been a way to tell whether the watch even produced a record. Four separate
  // investigations (Sessions 29, 83, 91 and 2026-09-09) each started by re-deriving that from
  // source. These two lines answer it: if the count is climbing and the percent is right, the
  // record is fine and the fault is downstream of the watch.
  NativeHeartbeatStats hb;
  pbl_analytics_native_get_heartbeat_stats(&hb);
  char hb_last[12] = "never";
  if (hb.last_logged_uptime_s > 0) {
    prv_format_duration(diag.uptime_seconds - hb.last_logged_uptime_s, hb_last, sizeof(hb_last));
  }

  char *text = app_zalloc_check(DETAIL_TEXT_MAX_LEN);
  // The silence block is deliberately near the top. It is the only place on the watch that says
  // what the voice detector is doing, and for three months the answer was "nothing" with no way
  // to tell whether the room was loud or the rule was unsatisfiable.
  //
  // "Level" is the high-passed pre-gain mean the detector actually judges, then the same frame
  // WITHOUT the high-pass, then the mode's quiet and resume thresholds. Those first two numbers
  // are the diagnosis: simulation over 116.5 h of this watch's own recordings could not reconcile
  // "never fires" with the shipped thresholds by a factor of nine, and sub-40 Hz wrist noise --
  // which Speex discards, so no recording can ever show it -- is the leading explanation. If raw
  // reads far above high-passed in a quiet room, that is the answer. "Window" is how much of the
  // arming window is currently quiet, so a room that never quite arms shows a number stalling
  // short of the mode's bar rather than no evidence at all.
  int written = snprintf(
      text, DETAIL_TEXT_MAX_LEN,
      "State: %s (%s)\nMic on: %s of %s\nHeartbeat: %" PRIu32 " ok %" PRIu32
      " lost"
      "\n  last %s ago at %u%%\nQuiet skipped: %s\nQuiet runs: %" PRIu32 "\nLevel: %" PRIu32
      " (raw %" PRIu32 ")\nQuiet<%" PRIu32 " resume>=%" PRIu32
      "%s\nWindow: %u%%"
      "\nCaptured: %" PRIu32 "\nSent: %" PRIu32 "\nBuffered: %" PRIu32 " B\nPeak: %" PRIu32
      " B\nDropped: %" PRIu32 "\nGaps: %" PRIu32 "\nBackpressure: %" PRIu32
      "\nMic conflicts: %" PRIu32 "\nFree heap: %" PRIu32 " B",
      pbl_i18n_get(prv_state_name(diag.state), data), prv_runlevel_name(diag.runlevel), mic_on,
      uptime, hb.logged, hb.failures, hb_last, (unsigned)hb.last_battery_soc_pct, skipped,
      diag.silence_runs, diag.silence_level, diag.silence_raw_level, diag.silence_enter_threshold,
      diag.silence_resume_threshold, diag.silence_suppressing ? " (skipping)" : "",
      (unsigned)(diag.silence_quiet_permille / 10), diag.captured_frames, diag.sent_frames,
      diag.spool_bytes, diag.spool_high_water_bytes, diag.dropped_overflow_frames, diag.gap_records,
      diag.send_backpressure_events, diag.mic_conflicts, diag.kernel_heap_free_bytes);

  // Audio the microphone's own queue lost before the service saw it. Nothing else reports it: the
  // samples are dropped, the stream carries on, and the sample count falls behind the clock.
  struct mic_source_drop_stats drops;
  mic_source_get_drop_stats(&drops);
  if (written > 0 && written < DETAIL_TEXT_MAX_LEN) {
    written += snprintf(text + written, DETAIL_TEXT_MAX_LEN - written,
                        "\nMic queue lost: %" PRIu32 " ms\nMic overruns: %" PRIu32,
                        drops.dropped_ms, drops.xruns);
  }
  // Where audio waits for the phone: the kernel heap holds seconds, the external RAM minutes.
  if (written > 0 && written < DETAIL_TEXT_MAX_LEN) {
    written += snprintf(text + written, DETAIL_TEXT_MAX_LEN - written,
                        "\nSpool: %s, room %" PRIu32 " KiB\nSpool bad records: %" PRIu32,
                        diag.spool_external ? "memory" : "heap", diag.spool_capacity_bytes / 1024,
                        diag.spool_check_failures);
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  AudioCompanionMemoryTrialStatus trial;
  audio_companion_memory_trial_get_status(&trial);
  if (written > 0 && written < DETAIL_TEXT_MAX_LEN) {
    written +=
        snprintf(text + written, DETAIL_TEXT_MAX_LEN - written,
                 "\n\nMemory: %" PRIu32 " KiB\nTrial runs: %" PRIu32 "\nWrote: %" PRIu32
                 " KiB\nRead back: %" PRIu32 " KiB\nBad words: %" PRIu32,
                 trial.ram_bytes / 1024, trial.sessions, (uint32_t)(trial.written_bytes / 1024),
                 (uint32_t)(trial.verified_bytes / 1024), trial.bad_words);
  }
  if (trial.bad_words > 0 && written > 0 && written < DETAIL_TEXT_MAX_LEN) {
    char after[12];
    prv_format_duration(trial.first_bad_uptime_s, after, sizeof(after));
    written += snprintf(text + written, DETAIL_TEXT_MAX_LEN - written,
                        "\nFirst at %08" PRIx32 " (%s)\n  wrote %08" PRIx32 "\n  read %08" PRIx32
                        "\n  %s after boot",
                        trial.first_bad_offset, trial.first_bad_was_held ? "held" : "fresh",
                        trial.first_bad_expected, trial.first_bad_found, after);
  }
#endif
  prv_push_detail_dialog(pbl_i18n_noop("Diagnostics"), text);
  app_free(text);
}

//! Compact "how long did that session last" for the restart list.
static void prv_format_duration(uint32_t seconds, char *buf, size_t buf_size) {
  if (seconds == 0) {
    snprintf(buf, buf_size, "?");
  } else if (seconds < 60) {
    snprintf(buf, buf_size, "%" PRIu32 "s", seconds);
  } else if (seconds < 60 * 60) {
    snprintf(buf, buf_size, "%" PRIu32 "m", seconds / 60);
  } else if (seconds < 24 * 60 * 60) {
    snprintf(buf, buf_size, "%" PRIu32 "h", seconds / (60 * 60));
  } else {
    snprintf(buf, buf_size, "%" PRIu32 "d", seconds / (24 * 60 * 60));
  }
}

//! Reboot flight recorder. Names the fault class *and* the task that stalled, and prints the raw
//! PC/LR/callback so an address can be symbolized against the firmware ELF -- "watchdog" alone
//! only says the watch hung, not what hung it.
static void prv_show_restarts(SettingsAudioCompanionData *data) {
  AudioCompanionRebootTrace trace;
  audio_companion_get_reboot_trace(&trace);
  const AudioCompanionRebootTraceEntry *last = audio_companion_reboot_trace_newest(&trace);

  char *text = app_zalloc_check(DETAIL_TEXT_MAX_LEN);
  if (!last) {
    snprintf(text, DETAIL_TEXT_MAX_LEN, "%s", pbl_i18n_get("No restarts recorded yet.", data));
    prv_push_detail_dialog(pbl_i18n_noop("Restarts"), text);
    app_free(text);
    return;
  }

  int written = snprintf(text, DETAIL_TEXT_MAX_LEN, "Total: %" PRIu16 "\nFaults: %" PRIu16,
                         trace.total_reboots, trace.total_error_reboots);
  if (trace.consecutive_fault_boots > 0 && written > 0 && written < DETAIL_TEXT_MAX_LEN) {
    written += snprintf(text + written, DETAIL_TEXT_MAX_LEN - written, "\nIn a row: %" PRIu8,
                        trace.consecutive_fault_boots);
  }

  // Lead with the sticky last fault: the ring is evicted by ordinary restarts, so after a crash
  // that forced a firmware reload this is often the only place the crash still exists.
  const AudioCompanionRebootTraceEntry *fault = audio_companion_reboot_trace_last_fault(&trace);
  if (fault && written > 0 && written < DETAIL_TEXT_MAX_LEN) {
    char ran_for[12];
    prv_format_duration(trace.last_fault_session_seconds, ran_for, sizeof(ran_for));
    written += snprintf(text + written, DETAIL_TEXT_MAX_LEN - written,
                        "\n\nLast fault: %s\nAfter: %s up\nAudio was %s",
                        audio_companion_reboot_trace_reason_name(fault->reason_code), ran_for,
                        (fault->flags & AudioCompanionRebootTraceFlagEnabled) ? "on" : "off");

    // Every stuck task, not just the most suspicious one: "KernelBG" alone and "KernelBG+Timers"
    // point at different bugs. The raw bitsets follow as a check on the decoding.
    char stuck_tasks[40];
    audio_companion_reboot_trace_stuck_tasks(fault, stuck_tasks, sizeof(stuck_tasks));
    if (stuck_tasks[0] != '\0' && written > 0 && written < DETAIL_TEXT_MAX_LEN) {
      written +=
          snprintf(text + written, DETAIL_TEXT_MAX_LEN - written, "\nStuck: %s\nWD %02x/%02x",
                   stuck_tasks, fault->watchdog_bits, fault->watchdog_mask);
    }
    if (fault->fault_pc && written > 0 && written < DETAIL_TEXT_MAX_LEN) {
      written += snprintf(text + written, DETAIL_TEXT_MAX_LEN - written,
                          "\nPC %08" PRIx32 "\nLR %08" PRIx32, fault->fault_pc, fault->fault_lr);
    }
    if (fault->fault_extra && written > 0 && written < DETAIL_TEXT_MAX_LEN) {
      written += snprintf(text + written, DETAIL_TEXT_MAX_LEN - written, "\nCB %08" PRIx32,
                          fault->fault_extra);
    }
  }

  // Then the recent history, newest first. Each line reports how long that session ran, which is
  // what separates a one-off after a day of uptime from a boot loop.
  if (written > 0 && written < DETAIL_TEXT_MAX_LEN) {
    written += snprintf(text + written, DETAIL_TEXT_MAX_LEN - written, "\n\nRecent:");
  }
  for (uint8_t i = 0; i < AUDIO_COMPANION_REBOOT_TRACE_ENTRIES; i++) {
    const AudioCompanionRebootTraceEntry *entry = audio_companion_reboot_trace_at(&trace, i);
    if (!entry || written <= 0 || written >= DETAIL_TEXT_MAX_LEN) {
      break;
    }
    const AudioCompanionRebootTraceEntry *older = audio_companion_reboot_trace_at(&trace, i + 1);
    char ran_for[12];
    prv_format_duration((older && entry->boot_wall_time > older->boot_wall_time)
                            ? (entry->boot_wall_time - older->boot_wall_time)
                            : 0,
                        ran_for, sizeof(ran_for));
    const char *stuck = audio_companion_reboot_trace_stuck_task_name(entry);
    written += snprintf(text + written, DETAIL_TEXT_MAX_LEN - written, "\n%s %s%s%s",
                        audio_companion_reboot_trace_reason_name(entry->reason_code), ran_for,
                        stuck ? " " : "", stuck ? stuck : "");
  }

  prv_push_detail_dialog(pbl_i18n_noop("Restarts"), text);
  app_free(text);
}

static void prv_deinit_cb(SettingsCallbacks *context) {
  SettingsAudioCompanionData *data = (SettingsAudioCompanionData *)context;
  if (data->update_timer) {
    app_timer_cancel(data->update_timer);
    data->update_timer = NULL;
  }
  pbl_i18n_free_all(context);
  app_free(context);
}

static void prv_update_timer_cb(void *context) {
  SettingsAudioCompanionData *data = context;
  settings_menu_mark_dirty(SettingsMenuItemAudioCompanion);
  data->update_timer = app_timer_register(STATUS_UPDATE_INTERVAL_MS, prv_update_timer_cb, data);
}

static void prv_appear_cb(SettingsCallbacks *context) {
  SettingsAudioCompanionData *data = (SettingsAudioCompanionData *)context;
  if (!data->update_timer) {
    data->update_timer = app_timer_register(STATUS_UPDATE_INTERVAL_MS, prv_update_timer_cb, data);
  }
}

static void prv_hide_cb(SettingsCallbacks *context) {
  SettingsAudioCompanionData *data = (SettingsAudioCompanionData *)context;
  if (data->update_timer) {
    app_timer_cancel(data->update_timer);
    data->update_timer = NULL;
  }
}

static uint16_t prv_num_rows_cb(SettingsCallbacks *context) {
  return AudioCompanionSettingsCount;
}

static const char *prv_silence_mode_name(AudioCompanionSilenceMode mode) {
  switch (mode) {
    case AudioCompanionSilenceModeOff:
      return pbl_i18n_noop("Off");
    case AudioCompanionSilenceModeLight:
      return pbl_i18n_noop("Light");
    case AudioCompanionSilenceModeBalanced:
      return pbl_i18n_noop("Balanced");
    case AudioCompanionSilenceModeAggressive:
      return pbl_i18n_noop("Aggressive");
    case AudioCompanionSilenceModeCount:
      break;
  }
  return pbl_i18n_noop("Light");
}

static AudioCompanionSilenceMode prv_next_silence_mode(AudioCompanionSilenceMode mode) {
  switch (mode) {
    case AudioCompanionSilenceModeOff:
      return AudioCompanionSilenceModeLight;
    case AudioCompanionSilenceModeLight:
      return AudioCompanionSilenceModeBalanced;
    case AudioCompanionSilenceModeBalanced:
      return AudioCompanionSilenceModeAggressive;
    case AudioCompanionSilenceModeAggressive:
    case AudioCompanionSilenceModeCount:
      return AudioCompanionSilenceModeOff;
  }
  return AudioCompanionSilenceModeLight;
}

static void prv_draw_row_cb(SettingsCallbacks *context, GContext *ctx, const Layer *cell_layer,
                            uint16_t row, bool selected) {
  SettingsAudioCompanionData *data = (SettingsAudioCompanionData *)context;
  const char *title = NULL;
  const char *subtitle = NULL;
  //! Composed subtitles are already in the display language and must NOT go through pbl_i18n_get():
  //! an untranslatable msgid is inserted into the per-owner i18n cache and only released by
  //! pbl_i18n_free_all(), so a subtitle that changes on every redraw would grow that cache twice a
  //! second for as long as the screen is open. (The receiver name is arbitrary user text and has
  //! no business in a translation cache either.)
  bool subtitle_is_composed = false;
  char receiver_name[AUDIO_COMPANION_MAX_RECEIVER_NAME_BYTES + 1] = {0};
  char restarts_summary[24] = {0};
  char silence_summary[32] = {0};
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
  char memory_summary[32] = {0};
#endif

  switch ((AudioCompanionSettingsItem)row) {
    case AudioCompanionSettingsToggle:
      title = pbl_i18n_noop("Background Audio");
      subtitle = audio_companion_is_enabled() ? pbl_i18n_noop("On") : pbl_i18n_noop("Off");
      break;
    case AudioCompanionSettingsStatus:
      title = pbl_i18n_noop("Status");
      subtitle = prv_state_name(audio_companion_get_state());
      break;
    case AudioCompanionSettingsRestarts: {
      title = pbl_i18n_noop("Restarts");
      AudioCompanionRebootTrace trace;
      audio_companion_get_reboot_trace(&trace);
      const AudioCompanionRebootTraceEntry *last = audio_companion_reboot_trace_newest(&trace);
      const AudioCompanionRebootTraceEntry *fault = audio_companion_reboot_trace_last_fault(&trace);
      if (!last) {
        subtitle = pbl_i18n_noop("None");
      } else if (fault) {
        // Surface the fault, not the benign restart that happened to come after it -- reloading
        // firmware to recover from a crash would otherwise hide the crash behind "FW Update".
        snprintf(restarts_summary, sizeof(restarts_summary), "%s (%" PRIu16 " faults)",
                 audio_companion_reboot_trace_reason_name(fault->reason_code),
                 trace.total_error_reboots);
        subtitle = restarts_summary;
        subtitle_is_composed = true;
      } else {
        snprintf(restarts_summary, sizeof(restarts_summary), "%s (%" PRIu16 ")",
                 audio_companion_reboot_trace_reason_name(last->reason_code), trace.total_reboots);
        subtitle = restarts_summary;
        subtitle_is_composed = true;
      }
      break;
    }
    case AudioCompanionSettingsSkipSilence: {
      title = pbl_i18n_noop("Skip Silence");
      const AudioCompanionSilenceMode mode = audio_companion_get_silence_mode();
      subtitle = prv_silence_mode_name(mode);
      if (mode == AudioCompanionSilenceModeOff) {
        break;
      }
      // The mode name alone answers nothing. While the microphone is running, show the live
      // pre-gain level against the mode's threshold, because that is the one number that says
      // whether this room can ever be quiet enough; otherwise show how much quiet has actually
      // been skipped, which is the number that says whether the feature has ever worked. This row
      // redraws every STATUS_UPDATE_INTERVAL_MS, so the level reading is live.
      AudioCompanionDiagnostics diag;
      audio_companion_get_diagnostics(&diag);
      if (diag.state == AudioCompanionServiceStateStreaming) {
        snprintf(silence_summary, sizeof(silence_summary), "%s %" PRIu32 "/%" PRIu32 "%s",
                 pbl_i18n_get(subtitle, data), diag.silence_level, diag.silence_enter_threshold,
                 diag.silence_suppressing ? " skipping" : "");
      } else if (diag.suppressed_silence_frames > 0) {
        char skipped[12];
        prv_format_duration(prv_frames_to_seconds(diag.suppressed_silence_frames), skipped,
                            sizeof(skipped));
        snprintf(silence_summary, sizeof(silence_summary), "%s, %s skipped",
                 pbl_i18n_get(subtitle, data), skipped);
      } else {
        break;
      }
      subtitle = silence_summary;
      subtitle_is_composed = true;
      break;
    }
    case AudioCompanionSettingsReceiver:
      title = pbl_i18n_noop("Receiver");
      subtitle_is_composed =
          audio_companion_get_receiver_name(receiver_name, sizeof(receiver_name));
      subtitle = subtitle_is_composed ? receiver_name : pbl_i18n_noop("Not Paired");
      break;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
    case AudioCompanionSettingsMemoryTrial: {
      title = pbl_i18n_noop("Memory Trial");
      AudioCompanionMemoryTrialStatus trial;
      audio_companion_memory_trial_get_status(&trial);
      switch (trial.state) {
        case AudioCompanionMemoryTrialStateOff:
          subtitle = pbl_i18n_noop("Off");
          break;
        case AudioCompanionMemoryTrialStateStoppedAfterFault:
          subtitle = pbl_i18n_noop("Off after a restart");
          break;
        case AudioCompanionMemoryTrialStateUnavailable:
          subtitle = pbl_i18n_noop("Not available");
          break;
        case AudioCompanionMemoryTrialStateWaiting:
        case AudioCompanionMemoryTrialStateRunning:
          if (trial.written_bytes == 0) {
            subtitle = pbl_i18n_noop("On, waiting for audio");
            break;
          }
          // The two numbers that matter: how much has been through it, and whether any came
          // back wrong. Kilobytes until the first megabyte, which is nine minutes of speech away.
          const bool in_mb = trial.written_bytes >= (1024 * 1024);
          snprintf(memory_summary, sizeof(memory_summary), "%s%" PRIu32 " %s, %" PRIu32 " bad",
                   (trial.state == AudioCompanionMemoryTrialStateRunning) ? "On: " : "Waiting: ",
                   (uint32_t)(trial.written_bytes / (in_mb ? (1024 * 1024) : 1024)),
                   in_mb ? "MB" : "KB", trial.bad_words);
          subtitle = memory_summary;
          subtitle_is_composed = true;
          break;
      }
      break;
    }
    case AudioCompanionSettingsMemoryCheck: {
      title = pbl_i18n_noop("Memory Check");
      AudioCompanionMemoryTrialStatus trial;
      audio_companion_memory_trial_get_status(&trial);
      switch (trial.check_state) {
        case AudioCompanionMemoryCheckNever:
          subtitle = pbl_i18n_noop("Run now");
          break;
        case AudioCompanionMemoryCheckUnavailable:
          subtitle = pbl_i18n_noop("Not available");
          break;
        case AudioCompanionMemoryCheckRunning:
          snprintf(memory_summary, sizeof(memory_summary), "Checking %" PRIu32 "%%",
                   trial.check_bytes
                       ? (uint32_t)(((uint64_t)trial.check_done_bytes * 50) / trial.check_bytes)
                       : 0);
          subtitle = memory_summary;
          subtitle_is_composed = true;
          break;
        case AudioCompanionMemoryCheckPassed:
          snprintf(memory_summary, sizeof(memory_summary), "%" PRIu32 " MB OK, %" PRIu32 " ms",
                   trial.check_bytes / (1024 * 1024), trial.check_busy_ms);
          subtitle = memory_summary;
          subtitle_is_composed = true;
          break;
        case AudioCompanionMemoryCheckFailed:
          snprintf(memory_summary, sizeof(memory_summary), "%" PRIu32 " bad words",
                   trial.check_bad_words);
          subtitle = memory_summary;
          subtitle_is_composed = true;
          break;
      }
      break;
    }
#endif
    case AudioCompanionSettingsCount:
      break;
  }

  PBL_ASSERTN(title && subtitle);
  menu_cell_basic_draw(ctx, cell_layer, pbl_i18n_get(title, data),
                       subtitle_is_composed ? subtitle : pbl_i18n_get(subtitle, data), NULL);
}

static void prv_select_click_cb(SettingsCallbacks *context, uint16_t row) {
  SettingsAudioCompanionData *data = (SettingsAudioCompanionData *)context;
  switch ((AudioCompanionSettingsItem)row) {
    case AudioCompanionSettingsToggle:
      audio_companion_set_enabled(!audio_companion_is_enabled());
      settings_menu_reload_data(SettingsMenuItemAudioCompanion);
      settings_menu_mark_dirty(SettingsMenuItemAudioCompanion);
      break;
    case AudioCompanionSettingsStatus:
      prv_show_diagnostics(data);
      break;
    case AudioCompanionSettingsRestarts:
      prv_show_restarts(data);
      break;
    case AudioCompanionSettingsSkipSilence:
      audio_companion_set_silence_mode(prv_next_silence_mode(audio_companion_get_silence_mode()));
      settings_menu_reload_data(SettingsMenuItemAudioCompanion);
      settings_menu_mark_dirty(SettingsMenuItemAudioCompanion);
      break;
    case AudioCompanionSettingsReceiver: {
      char receiver_name[AUDIO_COMPANION_MAX_RECEIVER_NAME_BYTES + 1];
      if (audio_companion_get_receiver_name(receiver_name, sizeof(receiver_name))) {
        prv_show_forget_receiver_confirm(data);
      }
      break;
    }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL
    case AudioCompanionSettingsMemoryTrial:
      audio_companion_memory_trial_set_enabled(!audio_companion_memory_trial_is_on());
      settings_menu_reload_data(SettingsMenuItemAudioCompanion);
      settings_menu_mark_dirty(SettingsMenuItemAudioCompanion);
      break;
    case AudioCompanionSettingsMemoryCheck:
      // A second press while one runs does nothing; the row shows its progress.
      audio_companion_memory_trial_start_check();
      settings_menu_mark_dirty(SettingsMenuItemAudioCompanion);
      break;
#endif
    case AudioCompanionSettingsCount:
      break;
  }
}

static Window *prv_init(void) {
  SettingsAudioCompanionData *data = app_zalloc_check(sizeof(*data));
  data->callbacks = (SettingsCallbacks){
    .deinit = prv_deinit_cb,
    .draw_row = prv_draw_row_cb,
    .select_click = prv_select_click_cb,
    .num_rows = prv_num_rows_cb,
    .appear = prv_appear_cb,
    .hide = prv_hide_cb,
  };
#if PBL_ROUND
  // The glass is too narrow up there for the whole name.
  return settings_window_create_with_title(SettingsMenuItemAudioCompanion, pbl_i18n_noop("Audio"),
                                           &data->callbacks);
#else
  return settings_window_create(SettingsMenuItemAudioCompanion, &data->callbacks);
#endif
}

const SettingsModuleMetadata *settings_audio_companion_get_info(void) {
  static const SettingsModuleMetadata s_module_info = {
    .name = pbl_i18n_noop("Audio Companion"),
    .init = prv_init,
  };
  return &s_module_info;
}

#endif
