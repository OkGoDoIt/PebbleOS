/* SPDX-License-Identifier: Apache-2.0 */

#include <pebble/popups/audio_companion_dialog.h>

#ifdef CONFIG_SERVICE_AUDIO_COMPANION

#include <pebble/services/timeline/timeline_resources.h>
#include <pebble/ui/dialogs/expandable_dialog.h>
#include <pebble/ui/dialogs/simple_dialog.h>
#include <pebble/ui/system_ui.h>
#include <resource/resource_ids.auto.h>

Dialog *audio_companion_dialog_create(const char *name, const char *text, uint32_t large_icon,
                                      uint32_t tiny_icon, bool *expanded) {
  // The same choice timeline_actions.c makes for the result of an action.
  const bool fits = simple_dialog_does_text_fit(
      text, DISP_FRAME.size, timeline_resources_get_gsize(TimelineResourceSizeLarge),
      false /* has_status_bar */);
  Dialog *dialog;
  if (fits) {
    dialog = simple_dialog_get_dialog(simple_dialog_create(name));
  } else {
    ExpandableDialog *expandable = expandable_dialog_create(name);
    expandable_dialog_show_action_bar(expandable, false);
    expandable_dialog_set_select_action(expandable, RESOURCE_ID_INVALID,
                                        expandable_dialog_close_cb);
    dialog = expandable_dialog_get_dialog(expandable);
  }
  dialog_set_text(dialog, text);
  dialog_set_icon(dialog, fits ? large_icon : tiny_icon);
  if (expanded) {
    *expanded = !fits;
  }
  return dialog;
}

#endif // CONFIG_SERVICE_AUDIO_COMPANION
