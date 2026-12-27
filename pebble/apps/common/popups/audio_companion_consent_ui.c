/* SPDX-License-Identifier: Apache-2.0 */

#ifdef CONFIG_SERVICE_AUDIO_COMPANION

#include <stdio.h>
#include <string.h>

#include <pbl/i18n/i18n.h>
#include <pbl/kernel/malloc.h>
#include <pbl/logging/logging.h>
#include <pbl/util/string.h>

#include <pebble/applib/graphics/fonts.h>
#include <pebble/core/event_loop.h>
#include <pebble/core/pebble_tasks.h>
#include <pebble/graphics/ui/action_bar_layer.h>
#include <pebble/graphics/ui/theme.h>
#include <pebble/popups/audio_companion_consent_ui.h>
#include <pebble/services/audio_companion.h>
#include <pebble/ui/dialogs/actionable_dialog.h>
#include <pebble/ui/dialogs/actionable_dialog_private.h>
#include <pebble/ui/dialogs/confirmation_dialog.h>
#include <pebble/ui/dialogs/dialog.h>
#include <pebble/ui/modals/modal_manager.h>
#include <resource/resource_ids.auto.h>

PBL_LOG_MODULE_DECLARE(service_audio_companion, CONFIG_SERVICE_AUDIO_COMPANION_LOG_LEVEL);

typedef struct {
  ConfirmationDialog *dialog;
  bool responded;
  bool enable_prompt;
} AudioCompanionConsentPrompt;

static AudioCompanionConsentPrompt *s_prompt;

static void prv_finish_prompt(AudioCompanionConsentPrompt *prompt, bool granted) {
  if (!prompt || prompt->responded) {
    return;
  }

  prompt->responded = true;
  if (prompt->enable_prompt) {
    audio_companion_handle_enable_response(granted);
  } else {
    audio_companion_handle_consent_response(granted);
  }
  confirmation_dialog_pop(prompt->dialog);
}

static void prv_click_handler(ClickRecognizerRef recognizer, void *context) {
  AudioCompanionConsentPrompt *prompt = context;
  const bool granted = (click_recognizer_get_button_id(recognizer) == BUTTON_ID_UP);
  prv_finish_prompt(prompt, granted);
}

static void prv_click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_UP, prv_click_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_click_handler);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_click_handler);
}

static void prv_dialog_unload(void *context) {
  AudioCompanionConsentPrompt *prompt = context;
  if (prompt && !prompt->responded) {
    if (prompt->enable_prompt) {
      audio_companion_handle_enable_response(false);
    } else {
      audio_companion_handle_consent_response(false);
    }
  }
  if (s_prompt == prompt) {
    s_prompt = NULL;
  }
  pbl_free(prompt);
}

//! Runs on KernelMain: modal windows and their push animations use
//! KernelMain-owned UI state and must never be created from another task.
static void prv_show_consent_prompt_kernel_main_cb(void *data) {
  char *receiver_name = data;
  PBL_ASSERT_TASK(PebbleTask_Main);

  if (s_prompt) {
    // A stale prompt is still up (e.g. the requester disconnected and a new
    // request arrived before the dialog timed out): decline the new request.
    PBL_LOG_INFO("Audio companion consent prompt busy; declining new request");
    audio_companion_handle_consent_response(false);
    pbl_free(receiver_name);
    return;
  }
  PBL_LOG_INFO("Audio companion: showing consent prompt");

  AudioCompanionConsentPrompt *prompt = pbl_zalloc_check(sizeof(*prompt));
  ConfirmationDialog *confirmation_dialog = confirmation_dialog_create("Audio Companion");
  prompt->dialog = confirmation_dialog;

  Dialog *dialog = confirmation_dialog_get_dialog(confirmation_dialog);
  const char *fmt = pbl_i18n_get("Allow %s to stream background audio?", prompt);
  char *msg = pbl_zalloc_check(DIALOG_MAX_MESSAGE_LEN);
  snprintf(msg, DIALOG_MAX_MESSAGE_LEN, fmt,
           (receiver_name && receiver_name[0]) ? receiver_name : "Audio app");
  dialog_set_text(dialog, msg);
  dialog_set_background_color(dialog, GColorCobaltBlue);
  dialog_set_text_color(dialog, GColorWhite);
  if (system_theme_get_content_size() > PreferredContentSizeLarge) {
    // With a name in it the question is too long for the largest text size, and this dialog can't
    // scroll: Up and Down are its answers.
    actionable_dialog_set_text_font(PBL_CONTAINER_OF(dialog, ActionableDialog, dialog),
                                    fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
  }
  dialog_set_icon(dialog, RESOURCE_ID_VOICE_MICROPHONE_LARGE);
  dialog_set_timeout(dialog, AUDIO_COMPANION_CONSENT_TIMEOUT_SECONDS * 1000);
  const DialogCallbacks callbacks = {
    .unload = prv_dialog_unload,
  };
  dialog_set_callbacks(dialog, &callbacks, prompt);

  confirmation_dialog_set_click_config_provider(confirmation_dialog, prv_click_config_provider);
  ActionBarLayer *action_bar = confirmation_dialog_get_action_bar(confirmation_dialog);
  action_bar_layer_set_context(action_bar, prompt);

  s_prompt = prompt;
  pbl_i18n_free_all(prompt);
  pbl_free(msg);
  pbl_free(receiver_name);
  confirmation_dialog_push(confirmation_dialog,
                           modal_manager_get_window_stack(ModalPriorityGeneric));
}

static void prv_show_enable_prompt_kernel_main_cb(void *data) {
  PBL_ASSERT_TASK(PebbleTask_Main);

  if (s_prompt) {
    PBL_LOG_INFO("Audio companion prompt busy; declining enable request");
    audio_companion_handle_enable_response(false);
    return;
  }
  PBL_LOG_INFO("Audio companion: showing enable prompt");

  AudioCompanionConsentPrompt *prompt = pbl_zalloc_check(sizeof(*prompt));
  prompt->enable_prompt = true;
  ConfirmationDialog *confirmation_dialog = confirmation_dialog_create("Audio Companion");
  prompt->dialog = confirmation_dialog;

  Dialog *dialog = confirmation_dialog_get_dialog(confirmation_dialog);
  dialog_set_text(dialog, pbl_i18n_get("Turn on background audio streaming?", prompt));
  dialog_set_background_color(dialog, GColorCobaltBlue);
  dialog_set_text_color(dialog, GColorWhite);
  dialog_set_icon(dialog, RESOURCE_ID_VOICE_MICROPHONE_LARGE);
  dialog_set_timeout(dialog, AUDIO_COMPANION_CONSENT_TIMEOUT_SECONDS * 1000);
  const DialogCallbacks callbacks = {
    .unload = prv_dialog_unload,
  };
  dialog_set_callbacks(dialog, &callbacks, prompt);

  confirmation_dialog_set_click_config_provider(confirmation_dialog, prv_click_config_provider);
  ActionBarLayer *action_bar = confirmation_dialog_get_action_bar(confirmation_dialog);
  action_bar_layer_set_context(action_bar, prompt);

  s_prompt = prompt;
  pbl_i18n_free_all(prompt);
  confirmation_dialog_push(confirmation_dialog,
                           modal_manager_get_window_stack(ModalPriorityGeneric));
}

//! Consent handler. Called from the system task with the audio companion
//! service lock held, so defer all UI work to KernelMain.
static void prv_show_consent_prompt(const char *receiver_name) {
  char *name_copy = NULL;
  if (receiver_name && receiver_name[0]) {
    name_copy = pbl_strdup(receiver_name); // NULL on OOM -> generic copy
  }
  main_work_call(prv_show_consent_prompt_kernel_main_cb, name_copy);
}

static void prv_show_enable_prompt(void) {
  main_work_call(prv_show_enable_prompt_kernel_main_cb, NULL);
}

void audio_companion_consent_ui_init(void) {
  audio_companion_set_consent_handler(prv_show_consent_prompt);
  audio_companion_set_enable_handler(prv_show_enable_prompt);
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_UI_SHELL
#include <pbl/shell/shell.h>

static int prv_cmd_consent(const struct pbl_shell *sh, size_t argc, char **argv) {
  prv_show_consent_prompt(argc > 1 ? argv[1] : NULL);
  return 0;
}

static int prv_cmd_enable(const struct pbl_shell *sh, size_t argc, char **argv) {
  prv_show_enable_prompt();
  return 0;
}

PBL_SHELL_SUBCMD_SET_CREATE(sub_audio_ui);
PBL_SHELL_SUBCMD_ADD(sub_pebble, audio_ui, sub_audio_ui, "Audio companion screens", NULL, 0, 0);
PBL_SHELL_SUBCMD_ADD(sub_audio_ui, consent, NULL, "Ask to allow a receiver [name]", prv_cmd_consent,
                     1, 1);
PBL_SHELL_SUBCMD_ADD(sub_audio_ui, enable, NULL, "Ask to turn streaming on", prv_cmd_enable, 0, 0);
#endif

#else

void audio_companion_consent_ui_init(void) {
}

#endif
