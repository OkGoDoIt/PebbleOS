/* SPDX-License-Identifier: Apache-2.0 */

#include <pebble/popups/audio_companion_actions_ui.h>

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_PTT

#include <stdio.h>
#include <string.h>

#include <pbl/kernel/malloc.h>
#include <pbl/kernel/time.h>

#include <pebble/applib/graphics/fonts.h>
#include <pebble/applib/ui/vibes.h>
#include <pebble/apps/system/muse/muse_app.h>
#include <pebble/core/pebble_tasks.h>
#include <pebble/graphics/draw/graphics.h>
#include <pebble/graphics/text/text.h>
#include <pebble/graphics/ui/menu_layer.h>
#include <pebble/graphics/ui/window.h>
#include <pebble/graphics/ui/window_stack.h>
#include <pebble/services/audio_companion/assistant_view.h>
#include <pebble/services/audio_companion/watch_actions.h>
#include <pebble/services/evented_timer.h>
#include <pebble/services/light.h>
#include <pebble/services/notifications/notification_storage.h>
#include <pebble/services/notifications/notifications.h>
#include <pebble/services/timeline/attribute.h>
#include <pebble/services/timeline/item.h>
#include <pebble/services/timeline/timeline.h>
#include <pebble/ui/dialogs/dialog.h>
#include <pebble/ui/dialogs/simple_dialog.h>
#include <pebble/ui/modals/modal_manager.h>
#include <pebble/ui/system_ui.h>
#include <resource/resource_ids.auto.h>
#include <resource/timeline_resource_ids.auto.h>

#define ACTIONS_MARGIN (8)
//! A finished timer buzzes every 2 s for half a minute, or until it is dismissed.
#define TIMER_BUZZ_INTERVAL_MS (2000)
#define TIMER_BUZZ_COUNT       (15)

#define ACTIONS_ACCENT PBL_IF_COLOR_ELSE(GColorCobaltBlue, GColorBlack)

// ---- a timer ended ----

typedef struct {
  SimpleDialog *dialog;
  EventedTimerID buzz_timer;
  int buzzes;
  char text[AUDIO_COMPANION_WATCH_ACTION_LABEL_MAX_BYTES + 16];
} TimerCard;

static void prv_timer_buzz_cb(void *data) {
  TimerCard *card = data;
  if (++card->buzzes >= TIMER_BUZZ_COUNT) {
    evented_timer_cancel(card->buzz_timer);
    card->buzz_timer = EVENTED_TIMER_INVALID_ID;
    return;
  }
  vibes_long_pulse();
}

static void prv_timer_card_unload(void *context) {
  TimerCard *card = context;
  if (card->buzz_timer != EVENTED_TIMER_INVALID_ID) {
    evented_timer_cancel(card->buzz_timer);
  }
  vibes_cancel();
  pbl_free(card);
}

static void prv_timer_done_handler(const char *label) {
  PBL_ASSERT_TASK(PebbleTask_Main);
  TimerCard *card = pbl_zalloc_check(sizeof(*card));
  if (label && label[0]) {
    snprintf(card->text, sizeof(card->text), "%s\nTimer done", label);
  } else {
    strncpy(card->text, "Timer done", sizeof(card->text) - 1);
  }
  card->dialog = simple_dialog_create("Muse Timer");
  Dialog *dialog = simple_dialog_get_dialog(card->dialog);
  dialog_set_text(dialog, card->text);
  dialog_set_background_color(dialog, ACTIONS_ACCENT);
  dialog_set_text_color(dialog, GColorWhite);
  dialog_set_icon(dialog, RESOURCE_ID_ALARM_CLOCK_LARGE);
  const DialogCallbacks callbacks = {.unload = prv_timer_card_unload};
  dialog_set_callbacks(dialog, &callbacks, card);
  simple_dialog_push(card->dialog, modal_manager_get_window_stack(ModalPriorityAlert));

  light_enable_interaction();
  vibes_long_pulse();
  card->buzz_timer = evented_timer_register(TIMER_BUZZ_INTERVAL_MS, true, prv_timer_buzz_cb, card);
}

// ---- a notice ----

//! How long a notice stays up if nobody dismisses it.
#define NOTICE_TIMEOUT_MS (15 * 1000)

typedef struct {
  SimpleDialog *dialog;
  char text[AUDIO_COMPANION_WATCH_ACTION_NOTICE_MAX_BYTES + 1];
} NoticeCard;

static void prv_notice_unload(void *context) {
  pbl_free(context);
}

static void prv_notice_handler(const char *text) {
  PBL_ASSERT_TASK(PebbleTask_Main);
  NoticeCard *card = pbl_zalloc_check(sizeof(*card));
  strncpy(card->text, text, sizeof(card->text) - 1);
  card->dialog = simple_dialog_create("Muse Notice");
  Dialog *dialog = simple_dialog_get_dialog(card->dialog);
  dialog_set_text(dialog, card->text);
  dialog_set_background_color(dialog, ACTIONS_ACCENT);
  dialog_set_text_color(dialog, GColorWhite);
  dialog_set_icon(dialog, RESOURCE_ID_GENERIC_WARNING_LARGE);
  dialog_set_timeout(dialog, NOTICE_TIMEOUT_MS);
  const DialogCallbacks callbacks = {.unload = prv_notice_unload};
  dialog_set_callbacks(dialog, &callbacks, card);
  simple_dialog_push(card->dialog, modal_manager_get_window_stack(ModalPriorityGeneric));
  light_enable_interaction();
  vibes_short_pulse();
}

// ---- a choice ----

typedef struct {
  Window window;
  MenuLayer menu;
  uint8_t action_id;
  bool answered;
  EventedTimerID timeout_timer;
  WatchActionRequest request;
  GFont question_font;
  int16_t question_height;
  //! Where the question is on the screen while the first option is in the middle of it.
  int16_t question_top;
} ChoiceWindow;

static ChoiceWindow *s_choice;

#define CHOICE_ALIGNMENT PBL_IF_ROUND_ELSE(GTextAlignmentCenter, GTextAlignmentLeft)
//! On a round display, as wide as the rows that move up with the question.
#define CHOICE_QUESTION_MARGIN \
  PBL_IF_ROUND_ELSE(MENU_CELL_ROUND_UNFOCUSED_HORIZONTAL_INSET, ACTIONS_MARGIN)

static GFont prv_option_font(void) {
  return fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD);
}

//! The room for an option's text. On a round display, what a menu row there gives its own.
static int16_t prv_option_width(bool focused) {
  return PBL_DISPLAY_WIDTH - 2 * PBL_IF_ROUND_ELSE(focused
                                                       ? MENU_CELL_ROUND_FOCUSED_HORIZONTAL_INSET
                                                       : MENU_CELL_ROUND_UNFOCUSED_HORIZONTAL_INSET,
                                                   ACTIONS_MARGIN);
}

static int16_t prv_option_text_height(const char *option, bool focused) {
#if PBL_ROUND
  if (!focused) {
    return fonts_get_font_height(prv_option_font());
  }
#endif
  return graphics_text_layout_get_max_used_size(graphics_context_get_current_context(), option,
                                                prv_option_font(),
                                                GRect(0, 0, prv_option_width(focused), 1000),
                                                GTextOverflowModeWordWrap, CHOICE_ALIGNMENT, NULL)
      .h;
}

static int16_t prv_option_height(const char *option, bool focused) {
#if PBL_ROUND
  if (!focused) {
    return MENU_CELL_ROUND_UNFOCUSED_TALL_CELL_HEIGHT;
  }
#endif
  int16_t min = menu_cell_basic_cell_height();
#if PBL_ROUND
  // The text in it doesn't follow the text size, and the question needs the room.
  min = PBL_MIN(min, MENU_CELL_ROUND_FOCUSED_SHORT_CELL_HEIGHT);
#endif
  return PBL_MAX(min, prv_option_text_height(option, focused) + ACTIONS_MARGIN + 4);
}

static void prv_question_layout(const ChoiceWindow *choice, TextLayoutExtended *layout) {
  *layout = (TextLayoutExtended){};
#if PBL_ROUND
  graphics_text_attributes_enable_screen_text_flow((GTextLayoutCacheRef)layout, ACTIONS_MARGIN);
  graphics_text_attributes_enable_paging((GTextLayoutCacheRef)layout,
                                         GPoint(CHOICE_QUESTION_MARGIN, choice->question_top),
                                         GRect(0, 0, PBL_DISPLAY_WIDTH, PBL_DISPLAY_HEIGHT));
#endif
}

static void prv_measure_question(ChoiceWindow *choice, const char *font_key) {
  choice->question_font = fonts_get_system_font(font_key);
#if PBL_ROUND
  const int16_t below =
      (PBL_DISPLAY_HEIGHT - prv_option_height(choice->request.choose.options[0], true)) / 2;
#endif
  // On a round display the lines are as wide as the glass is where they are, and where they are
  // depends on how many there are.
  for (int pass = 0; pass < PBL_IF_ROUND_ELSE(3, 1); pass++) {
#if PBL_ROUND
    choice->question_top =
        PBL_MAX(ACTIONS_MARGIN, below - choice->question_height + ACTIONS_MARGIN / 2);
#endif
    TextLayoutExtended layout;
    prv_question_layout(choice, &layout);
    const GRect box = GRect(0, 0, PBL_DISPLAY_WIDTH - 2 * CHOICE_QUESTION_MARGIN, 1000);
    choice->question_height =
        graphics_text_layout_get_max_used_size(
            graphics_context_get_current_context(), choice->request.choose.question,
            choice->question_font, box, GTextOverflowModeWordWrap, CHOICE_ALIGNMENT,
            (GTextLayoutCacheRef)&layout)
            .h +
        2 * ACTIONS_MARGIN;
  }
#if PBL_ROUND
  if (choice->question_height > below && strcmp(font_key, FONT_KEY_GOTHIC_14_BOLD) != 0) {
    // Nothing scrolls above the first option: a long question has to fit there.
    prv_measure_question(choice, FONT_KEY_GOTHIC_14_BOLD);
  }
#endif
}

static void prv_choice_finish(ChoiceWindow *choice, uint8_t status, uint8_t index) {
  if (choice->answered) {
    return;
  }
  choice->answered = true;
  watch_actions_choice_result(choice->action_id, status, index);
  window_stack_remove(&choice->window, true);
}

static uint16_t prv_num_rows(MenuLayer *menu, uint16_t section, void *context) {
  ChoiceWindow *choice = context;
  return choice->request.choose.count;
}

static int16_t prv_header_height(MenuLayer *menu, uint16_t section, void *context) {
  ChoiceWindow *choice = context;
  return choice->question_height;
}

static void prv_draw_header(GContext *ctx, const Layer *cell, uint16_t section, void *context) {
  ChoiceWindow *choice = context;
  GRect box = layer_get_bounds_by_value(cell);
  box = grect_inset(
      box, GEdgeInsets(ACTIONS_MARGIN / 2, CHOICE_QUESTION_MARGIN, 0, CHOICE_QUESTION_MARGIN));
  TextLayoutExtended layout;
  prv_question_layout(choice, &layout);
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_draw_text(ctx, choice->request.choose.question, choice->question_font, box,
                     GTextOverflowModeWordWrap, CHOICE_ALIGNMENT, (GTextLayoutCacheRef)&layout);
}

static int16_t prv_cell_height(MenuLayer *menu, MenuIndex *index, void *context) {
  ChoiceWindow *choice = context;
  return prv_option_height(choice->request.choose.options[index->row],
                           menu_layer_is_index_selected(menu, index));
}

static void prv_draw_row(GContext *ctx, const Layer *cell, MenuIndex *index, void *context) {
  ChoiceWindow *choice = context;
  const char *option = choice->request.choose.options[index->row];
  const bool focused = menu_cell_layer_is_highlighted(cell);
  const GRect bounds = layer_get_bounds_by_value(cell);
  const int16_t width = prv_option_width(focused);
  const int16_t text = prv_option_text_height(option, focused);
  const GRect box =
      GRect((bounds.size.w - width) / 2, (bounds.size.h - text) / 2 - 4, width, text + 4);
  graphics_context_set_text_color(ctx, focused ? GColorWhite : GColorBlack);
  graphics_draw_text(ctx, option, prv_option_font(), box,
                     PBL_IF_ROUND_ELSE(focused, true) ? GTextOverflowModeWordWrap
                                                      : GTextOverflowModeTrailingEllipsis,
                     CHOICE_ALIGNMENT, NULL);
}

static void prv_select(MenuLayer *menu, MenuIndex *index, void *context) {
  prv_choice_finish(context, AudioCompanionWatchActionStatusDone, (uint8_t)index->row);
}

static void prv_choice_timeout_cb(void *data) {
  ChoiceWindow *choice = data;
  choice->timeout_timer = EVENTED_TIMER_INVALID_ID;
  prv_choice_finish(choice, AudioCompanionWatchActionStatusTimedOut, 0);
}

static void prv_choice_unload(Window *window) {
  ChoiceWindow *choice = window_get_user_data(window);
  if (!choice->answered) {
    // Back, or taken off the screen some other way: the wearer didn't pick.
    choice->answered = true;
    watch_actions_choice_result(choice->action_id, AudioCompanionWatchActionStatusDeclined, 0);
  }
  if (choice->timeout_timer != EVENTED_TIMER_INVALID_ID) {
    evented_timer_cancel(choice->timeout_timer);
  }
  menu_layer_deinit(&choice->menu);
  window_deinit(&choice->window);
  if (s_choice == choice) {
    s_choice = NULL;
  }
  pbl_free(choice);
}

static void prv_choose_handler(uint8_t action_id, const WatchActionRequest *request) {
  PBL_ASSERT_TASK(PebbleTask_Main);
  if (s_choice) {
    watch_actions_choice_result(action_id, AudioCompanionWatchActionStatusFailed, 0);
    return;
  }
  ChoiceWindow *choice = pbl_zalloc(sizeof(*choice));
  if (!choice) {
    watch_actions_choice_result(action_id, AudioCompanionWatchActionStatusFailed, 0);
    return;
  }
  choice->action_id = action_id;
  choice->request = *request;
  prv_measure_question(choice, FONT_KEY_GOTHIC_18_BOLD);

  window_init(&choice->window, WINDOW_NAME("Muse Choice"));
  window_set_user_data(&choice->window, choice);
  window_set_window_handlers(&choice->window, &(WindowHandlers){.unload = prv_choice_unload});
  Layer *root = window_get_root_layer(&choice->window);
  menu_layer_init(&choice->menu, &root->bounds);
  menu_layer_set_callbacks(&choice->menu, choice,
                           &(MenuLayerCallbacks){
                             .get_num_rows = prv_num_rows,
                             .get_header_height = prv_header_height,
                             .draw_header = prv_draw_header,
                             .get_cell_height = prv_cell_height,
                             .draw_row = prv_draw_row,
                             .select_click = prv_select,
                           });
  menu_layer_set_highlight_colors(&choice->menu, ACTIONS_ACCENT, GColorWhite);
  menu_layer_set_click_config_onto_window(&choice->menu, &choice->window);
  layer_add_child(root, menu_layer_get_layer(&choice->menu));

  s_choice = choice;
  window_stack_push(modal_manager_get_window_stack(ModalPriorityGeneric), &choice->window, true);
  choice->timeout_timer = evented_timer_register(request->choose.timeout_s * 1000, false,
                                                 prv_choice_timeout_cb, choice);
  light_enable_interaction();
  vibes_short_pulse();
}

static void prv_dismiss_handler(void) {
  PBL_ASSERT_TASK(PebbleTask_Main);
  if (!s_choice) {
    return;
  }
  // The question's asker is gone: nothing to answer, nothing to send.
  s_choice->answered = true;
  window_stack_remove(&s_choice->window, true);
}

// ---- an answer that arrived while Muse was closed ----

//! The answer (up to 1536 bytes) and its options as a list.
#define MUSE_NOTIFICATION_BODY_BYTES        \
  (AUDIO_COMPANION_ASSISTANT_ANSWER_BYTES + \
   AUDIO_COMPANION_ASSISTANT_MAX_OPTIONS * (AUDIO_COMPANION_ASSISTANT_OPTION_BYTES + 4) + 4)

static void *prv_notification_build(const AudioCompanionAssistantView *view) {
  char *body = pbl_malloc(MUSE_NOTIFICATION_BODY_BYTES);
  if (!body) {
    return NULL;
  }
  assistant_view_notification_body(view, body, MUSE_NOTIFICATION_BODY_BYTES);
  const bool failed = view->phase == AudioCompanionAssistantPhaseError;

  AttributeList attrs = {0};
  attribute_list_add_cstring(&attrs, AttributeIdTitle, "Muse");
  if (view->heard[0]) {
    // What was asked, above what Muse said about it.
    attribute_list_add_cstring(&attrs, AttributeIdSubtitle, view->heard);
  }
  attribute_list_add_cstring(&attrs, AttributeIdBody, body);
  attribute_list_add_uint32(&attrs, AttributeIdIconTiny, TIMELINE_RESOURCE_GENERIC_QUESTION);
  attribute_list_add_uint8(&attrs, AttributeIdBgColor,
                           PBL_IF_COLOR_ELSE(GColorCobaltBlueARGB8, GColorDarkGrayARGB8));

  // Muse's options first (picking one answers it), then back into the conversation, then away.
  const uint8_t options = failed ? 0 : view->option_count;
  AttributeList option_attrs[AUDIO_COMPANION_ASSISTANT_MAX_OPTIONS] = {0};
  AttributeList open_attrs = {0};
  AttributeList dismiss_attrs = {0};
  TimelineItemAction actions[AUDIO_COMPANION_ASSISTANT_MAX_OPTIONS + 2];
  uint8_t count = 0;
  for (uint8_t i = 0; i < options; i++) {
    if (!view->options[i][0]) {
      continue;
    }
    attribute_list_add_cstring(&option_attrs[i], AttributeIdTitle, view->options[i]);
    attribute_list_add_uint32(&option_attrs[i], AttributeIdLaunchCode,
                              AUDIO_COMPANION_ASSISTANT_LAUNCH_PICK_CODE(view->turn, i));
    actions[count] = (TimelineItemAction){
      .id = count,
      .type = TimelineItemActionTypeOpenWatchApp,
      .attr_list = option_attrs[i]
    };
    count++;
  }
  attribute_list_add_cstring(&open_attrs, AttributeIdTitle, failed ? "Try Again" : "Reply");
  attribute_list_add_uint32(&open_attrs, AttributeIdLaunchCode,
                            AUDIO_COMPANION_ASSISTANT_LAUNCH_OPEN_CODE(view->turn));
  actions[count] = (TimelineItemAction){
    .id = count,
    .type = TimelineItemActionTypeOpenWatchApp,
    .attr_list = open_attrs
  };
  count++;
  attribute_list_add_cstring(&dismiss_attrs, AttributeIdTitle, "Dismiss");
  actions[count] = (TimelineItemAction){
    .id = count,
    .type = TimelineItemActionTypeDismiss,
    .attr_list = dismiss_attrs
  };
  count++;

  TimelineItemActionGroup group = {.num_actions = count, .actions = actions};
  TimelineItem *item = timeline_item_create_with_attributes(
      pbl_realtime(), 0, TimelineItemTypeNotification, LayoutIdNotification, &attrs, &group);
  if (item) {
    item->header.from_watch = true;
    item->header.parent_id = (Uuid)MUSE_APP_UUID;
  }
  for (uint8_t i = 0; i < AUDIO_COMPANION_ASSISTANT_MAX_OPTIONS; i++) {
    attribute_list_destroy_list(&option_attrs[i]);
  }
  attribute_list_destroy_list(&open_attrs);
  attribute_list_destroy_list(&dismiss_attrs);
  attribute_list_destroy_list(&attrs);
  pbl_free(body);
  return item;
}

static void prv_notification_post(void *built, Uuid *id_out) {
  TimelineItem *item = built;
  *id_out = item->header.id;
  // An ordinary notification, so Quiet Time, the filter, vibes and the list all apply.
  notifications_add_notification(item);
  timeline_item_destroy(item);
}

static void prv_notification_remove(const Uuid *id) {
  if (!notification_storage_notification_exists(id)) {
    return;
  }
  notification_storage_remove(id);
  Uuid removed = *id;
  notifications_handle_notification_removed(&removed);
}

bool audio_companion_assistant_open_from_notification(const TimelineItem *item) {
  static const Uuid muse = MUSE_APP_UUID;
  if (!item || !uuid_equal(&item->header.parent_id, &muse)) {
    return false;
  }
  for (uint8_t i = 0; i < item->action_group.num_actions; i++) {
    const TimelineItemAction *action = &item->action_group.actions[i];
    if (action->type != TimelineItemActionTypeOpenWatchApp) {
      continue;
    }
    const uint32_t code = attribute_get_uint32(&action->attr_list, AttributeIdLaunchCode, 0);
    if ((code & AUDIO_COMPANION_ASSISTANT_LAUNCH_OPEN_AT) ||
        code == AUDIO_COMPANION_ASSISTANT_LAUNCH_OPEN) {
      // Back into the conversation, at this exchange, as if Muse had never been left.
      timeline_invoke_action(item, action, NULL);
      return true;
    }
  }
  return false;
}

bool audio_companion_assistant_open_notification(const Uuid *id) {
  TimelineItem item;
  if (!id || !notification_storage_get(id, &item)) {
    return false;
  }
  const bool opened = audio_companion_assistant_open_from_notification(&item);
  timeline_item_free_allocated_buffer(&item);
  return opened;
}

static const AudioCompanionAssistantNotifier s_notifier = {
  .build = prv_notification_build,
  .post = prv_notification_post,
  .remove = prv_notification_remove,
};

void audio_companion_actions_ui_init(void) {
  watch_actions_set_ui_handlers(prv_choose_handler, prv_timer_done_handler, prv_dismiss_handler);
  watch_actions_set_notice_handler(prv_notice_handler);
  audio_companion_assistant_set_notifier(&s_notifier);
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_UI_SHELL
#include <pbl/shell/shell.h>

#include <pebble/core/event_loop.h>
#include <pebble/shell/system_theme.h>

static void prv_shell_timer_cb(void *data) {
  prv_timer_done_handler(data);
  pbl_free(data);
}

static int prv_cmd_timer(const struct pbl_shell *sh, size_t argc, char **argv) {
  main_work_call(prv_shell_timer_cb, argc > 1 ? pbl_strdup(argv[1]) : NULL);
  return 0;
}

static void prv_shell_notice_cb(void *data) {
  prv_notice_handler(data);
  pbl_free(data);
}

static int prv_cmd_notice(const struct pbl_shell *sh, size_t argc, char **argv) {
  main_work_call(prv_shell_notice_cb, pbl_strdup(argv[1]));
  return 0;
}

static void prv_shell_choose_cb(void *data) {
  prv_choose_handler(1, data);
  pbl_free(data);
}

#define SHELL_LONGEST_QUESTION                                                       \
  "Both Dana and Sam asked about Saturday at noon, and the picnic moved to Sunday. " \
  "Which one should I put on your calendar?"

static int prv_cmd_choose(const struct pbl_shell *sh, size_t argc, char **argv) {
  WatchActionRequest *request = pbl_zalloc_check(sizeof(*request));
  request->kind = AudioCompanionWatchActionChoose;
  request->choose.timeout_s = 120;
  // The longest question there can be is too long for a shell command.
  const char *question = strcmp(argv[1], "longest") == 0 ? SHELL_LONGEST_QUESTION : argv[1];
  strncpy(request->choose.question, question, sizeof(request->choose.question) - 1);
  for (size_t i = 2; i < argc && i - 2 < AUDIO_COMPANION_WATCH_ACTION_MAX_OPTIONS; i++) {
    strncpy(request->choose.options[i - 2], argv[i], sizeof(request->choose.options[0]) - 1);
    request->choose.count++;
  }
  main_work_call(prv_shell_choose_cb, request);
  return 0;
}

typedef struct {
  const char *name;
  AudioCompanionAssistantPhase phase;
  uint8_t turn;
  uint8_t error;
  bool from_receiver;
  uint16_t minutes_ago;
  uint16_t recorded_ds;
  const char *status;
  const char *heard;
  const char *answer;
  const char *options[AUDIO_COMPANION_ASSISTANT_MAX_OPTIONS];
} ShellView;

//! Four pages on a round display, five screens on a rectangular one.
#define SHELL_ESSAY_START                                                                      \
  "Here is the plan for Saturday. The picnic starts at noon by the lake, on the grass behind " \
  "the boathouse, and Dana has the key to the gate.\n\nSam is bringing the salad and the big " \
  "blanket. Oliver has the folding chairs, and says the grill needs charcoal, so stop for a "  \
  "bag on the way.\n\nIt looks dry until four, then showers. "
#define SHELL_ESSAY_END                                                                          \
  "Pack the tarp anyway, since the last forecast was wrong too.\n\nParking fills up by eleven. " \
  "The lot past the bridge is a longer walk but it is free, and there is room for both "         \
  "cars.\n\nWant me to remind you about any of these?"

static const ShellView s_shell_views[] = {
  {.name = "ask", .phase = AudioCompanionAssistantPhaseIdle},
  {.name = "listening",
   .phase = AudioCompanionAssistantPhaseListening,
   .turn = 1,
   .recorded_ds = 60},
  {.name = "sending", .phase = AudioCompanionAssistantPhaseSending, .turn = 1},
  {.name = "thinking",
   .phase = AudioCompanionAssistantPhaseWaiting,
   .turn = 1,
   .heard = "how far did I walk yesterday"},
  {.name = "searching",
   .phase = AudioCompanionAssistantPhaseWaiting,
   .turn = 1,
   .status = "Searching your notes",
   .heard = "what did Dana say about the picnic on Saturday and who is bringing the salad"},
  {.name = "short",
   .phase = AudioCompanionAssistantPhaseDone,
   .turn = 1,
   .heard = "how far did I walk yesterday",
   .answer = "You walked 6.2 km yesterday, about 8,100 steps."},
  {.name = "followup",
   .phase = AudioCompanionAssistantPhaseDone,
   .turn = 2,
   .heard = "and the day before",
   .answer = "4.8 km the day before, so yesterday was a little more."},
  {.name = "options",
   .phase = AudioCompanionAssistantPhaseDone,
   .turn = 1,
   .heard = "quiz me",
   .answer = "What is 2 times 7?",
   .options = {"A: 12", "B: 14", "C: 16"}},
  {.name = "long",
   .phase = AudioCompanionAssistantPhaseDone,
   .turn = 1,
   .heard = "Set a smart alarm for approximately 11.8 AM.",
   .answer = "That time came through unclear - approximately 11.8 AM - and I don't want to set "
             "the wrong alarm.\n\nAlso, the tool I have only sets an exact one-time alarm, no "
             "smart-wake window.\n\nDid you mean one of these?",
   .options = {"11:48 AM", "11:08 AM", "The next one after lunch, at 1:18 PM", "11:58 AM"}},
  {.name = "message",
   .phase = AudioCompanionAssistantPhaseDone,
   .turn = 200,
   .from_receiver = true,
   .minutes_ago = 20,
   .answer = "Your 3 PM with Sam moved to 4. I updated your calendar."},
  {.name = "working",
   .phase = AudioCompanionAssistantPhaseError,
   .turn = 1,
   .error = AudioCompanionAssistantErrorStillWorking,
   .heard = "plan the picnic"},
  {.name = "setup",
   .phase = AudioCompanionAssistantPhaseError,
   .turn = 1,
   .error = AudioCompanionAssistantErrorNotSetUp},
  {.name = "unreachable",
   .phase = AudioCompanionAssistantPhaseError,
   .turn = 1,
   .error = AudioCompanionAssistantErrorUnreachable,
   .heard = "how far did I walk yesterday"},
  {.name = "noanswer",
   .phase = AudioCompanionAssistantPhaseError,
   .turn = 1,
   .error = AudioCompanionAssistantErrorNoAnswer,
   .heard = "how far did I walk yesterday"},
  {.name = "nocatch",
   .phase = AudioCompanionAssistantPhaseError,
   .turn = 1,
   .error = AudioCompanionAssistantErrorDidNotCatch},
  {.name = "busy",
   .phase = AudioCompanionAssistantPhaseError,
   .turn = 1,
   .error = AudioCompanionAssistantErrorBusy,
   .heard = "how far did I walk yesterday"},
  {.name = "essay_start",
   .phase = AudioCompanionAssistantPhaseAnswering,
   .turn = 1,
   .heard = "what is the plan for Saturday",
   .answer = SHELL_ESSAY_START},
  {.name = "essay_more",
   .phase = AudioCompanionAssistantPhaseAnswering,
   .turn = 1,
   .heard = "what is the plan for Saturday",
   .answer = SHELL_ESSAY_START SHELL_ESSAY_END},
  {.name = "essay",
   .phase = AudioCompanionAssistantPhaseDone,
   .turn = 1,
   .heard = "what is the plan for Saturday",
   .answer = SHELL_ESSAY_START SHELL_ESSAY_END,
   .options =
       {"Buy charcoal", "Pack the tarp", "Leave by half past ten to get a parking spot",
        "All three", "None of them"}},
  {.name = "nophone",
   .phase = AudioCompanionAssistantPhaseError,
   .turn = 1,
   .error = AUDIO_COMPANION_ASSISTANT_ERROR_PHONE_UNAVAILABLE},
};

static AudioCompanionAssistantView *prv_shell_find_view(const char *name) {
  for (size_t i = 0; i < sizeof(s_shell_views) / sizeof(s_shell_views[0]); i++) {
    const ShellView *from = &s_shell_views[i];
    if (strcmp(from->name, name) != 0) {
      continue;
    }
    AudioCompanionAssistantView *view = pbl_zalloc_check(sizeof(*view));
    view->turn = from->turn;
    view->phase = from->phase;
    view->error = from->error;
    view->from_receiver = from->from_receiver;
    view->max_seconds = 15;
    view->recorded_ds = from->recorded_ds;
    view->began_at = pbl_realtime() - from->minutes_ago * 60;
    strncpy(view->status, from->status ? from->status : "", sizeof(view->status) - 1);
    strncpy(view->heard, from->heard ? from->heard : "", sizeof(view->heard) - 1);
    strncpy(view->answer, from->answer ? from->answer : "", sizeof(view->answer) - 1);
    for (int o = 0; o < AUDIO_COMPANION_ASSISTANT_MAX_OPTIONS && from->options[o]; o++) {
      strncpy(view->options[o], from->options[o], sizeof(view->options[o]) - 1);
      view->option_count++;
    }
    return view;
  }
  return NULL;
}

static int prv_cmd_view(const struct pbl_shell *sh, size_t argc, char **argv) {
  if (argc < 2) {
    audio_companion_assistant_shell_view(NULL);
    return 0;
  }
  AudioCompanionAssistantView *view = prv_shell_find_view(argv[1]);
  if (!view) {
    for (size_t i = 0; i < sizeof(s_shell_views) / sizeof(s_shell_views[0]); i++) {
      pbl_shell_print(sh, "%s", s_shell_views[i].name);
    }
    return -1;
  }
  long turn;
  if (argc > 2 && pbl_shell_strtol(argv[2], &turn) == 0) {
    view->turn = (uint8_t)turn;
  }
  audio_companion_assistant_shell_view(view);
  pbl_free(view);
  return 0;
}

static void prv_shell_notify_cb(void *data) {
  Uuid id;
  void *built = prv_notification_build(data);
  if (built) {
    prv_notification_post(built, &id);
  }
  pbl_free(data);
}

static int prv_cmd_notify(const struct pbl_shell *sh, size_t argc, char **argv) {
  AudioCompanionAssistantView *view = prv_shell_find_view(argv[1]);
  if (!view) {
    return -1;
  }
  main_work_call(prv_shell_notify_cb, view);
  return 0;
}

static void prv_shell_text_size_cb(void *data) {
  system_theme_set_content_size((PreferredContentSize)(uintptr_t)data);
}

static int prv_cmd_text_size(const struct pbl_shell *sh, size_t argc, char **argv) {
  long size;
  if (pbl_shell_strtol(argv[1], &size) != 0) {
    return -1;
  }
  main_work_call(prv_shell_text_size_cb, (void *)(uintptr_t)size);
  return 0;
}

PBL_SHELL_SUBCMD_ADD(sub_audio_ui, timer, NULL, "A timer ended [label]", prv_cmd_timer, 1, 1);
PBL_SHELL_SUBCMD_ADD(sub_audio_ui, notice, NULL, "Show a notice <text>", prv_cmd_notice, 2, 0);
PBL_SHELL_SUBCMD_ADD(sub_audio_ui, choose, NULL, "Ask a question <question> <option>...",
                     prv_cmd_choose, 3, AUDIO_COMPANION_WATCH_ACTION_MAX_OPTIONS - 1);
PBL_SHELL_SUBCMD_ADD(sub_audio_ui, view, NULL, "What the assistant's screen shows [name [turn]]",
                     prv_cmd_view, 1, 2);
PBL_SHELL_SUBCMD_ADD(sub_audio_ui, text_size, NULL, "Set the text size <PreferredContentSize>",
                     prv_cmd_text_size, 2, 0);
PBL_SHELL_SUBCMD_ADD(sub_audio_ui, notify, NULL, "Post an answer's notification <name>",
                     prv_cmd_notify, 2, 0);
#endif

#else

void audio_companion_actions_ui_init(void) {
}

bool audio_companion_assistant_open_from_notification(const TimelineItem *item) {
  return false;
}

bool audio_companion_assistant_open_notification(const Uuid *id) {
  return false;
}

#endif
