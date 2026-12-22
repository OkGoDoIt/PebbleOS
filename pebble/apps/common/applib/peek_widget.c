/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl/kernel/syscall.h>
#include <pbl/util/math.h>

#include <pebble/applib/peek_widget_private.h>
#include <pebble/core/pebble_tasks.h>
#include <pebble/process_management/app_manager.h>
#include <pebble/process_management/worker_manager.h>
#include <pebble/services/peek_widgets.h>
#include <pebble/shell/prefs.h>
#include <pebble/syscalls.h>

#ifdef CONFIG_SERVICE_PEEK_WIDGETS
static_assert(PEEK_WIDGET_TITLE_MAX_LEN == PEEK_WIDGET_APP_TITLE_MAX_LEN,
              "SDK and service title limits must agree");
static_assert(PEEK_WIDGET_SUBTITLE_MAX_LEN == PEEK_WIDGET_APP_SUBTITLE_MAX_LEN,
              "SDK and service subtitle limits must agree");

//! The calling process's UUID, resolved kernel-side so an app can only touch its own widget.
static bool prv_get_calling_process_uuid(Uuid *uuid_out) {
  const PebbleProcessMd *md = (pebble_task_get_current() == PebbleTask_Worker)
                                  ? worker_manager_get_current_worker_md()
                                  : app_manager_get_current_app_md();
  if (!md) {
    return false;
  }
  *uuid_out = md->uuid;
  return true;
}
#endif

PBL_SYSCALL(PeekWidgetResult, sys_peek_widget_publish, (IN, const PeekWidgetPublishArgs *, args)) {
#ifdef CONFIG_SERVICE_PEEK_WIDGETS
  PeekWidgetPublishArgs args_copy = *args;
  args_copy.title[PEEK_WIDGET_TITLE_MAX_LEN] = '\0';
  args_copy.subtitle[PEEK_WIDGET_SUBTITLE_MAX_LEN] = '\0';
  if (args_copy.title[0] == '\0') {
    return PEEK_WIDGET_RESULT_INVALID_ARGS;
  }
  if (!quick_view_prefs_get_apps_enabled()) {
    return PEEK_WIDGET_RESULT_DISABLED;
  }
  PeekWidgetAppPublish publish = {
    .icon = args_copy.icon,
    .title = args_copy.title,
    .subtitle = args_copy.subtitle,
    .launch_code = args_copy.launch_code,
    .timeout_s = args_copy.timeout_s,
  };
  if (!prv_get_calling_process_uuid(&publish.owner)) {
    return PEEK_WIDGET_RESULT_INVALID_ARGS;
  }
  return peek_widgets_publish_app_widget(&publish) ? PEEK_WIDGET_RESULT_SUCCESS
                                                   : PEEK_WIDGET_RESULT_INVALID_ARGS;
#else
  return PEEK_WIDGET_RESULT_DISABLED;
#endif
}

PBL_SYSCALL(void, sys_peek_widget_withdraw) {
#ifdef CONFIG_SERVICE_PEEK_WIDGETS
  Uuid uuid;
  if (prv_get_calling_process_uuid(&uuid)) {
    peek_widgets_withdraw_app_widget(&uuid);
  }
#endif
}

//! Copies src into dest, truncating to max_len bytes on a UTF-8 codepoint boundary.
static void prv_copy_and_truncate(char *dest, size_t max_len, const char *src) {
  const size_t src_length = src ? strlen(src) : 0;
  size_t cropped = PBL_MIN(max_len, src_length);
  if (cropped < src_length) {
    // We cut: if it landed inside a multi-byte sequence, drop the partial trailing bytes.
    while ((cropped > 0) && (((uint8_t)src[cropped] & 0xC0) == 0x80)) {
      cropped--;
    }
  }
  if (cropped) {
    memcpy(dest, src, cropped);
  }
  dest[cropped] = '\0';
}

PeekWidgetResult peek_widget_publish(const PeekWidgetInfo *info) {
  if (!info || !info->title || (info->title[0] == '\0')) {
    return PEEK_WIDGET_RESULT_INVALID_ARGS;
  }
  PeekWidgetPublishArgs args = {
    .icon = info->icon,
    .launch_code = info->launch_code,
    .timeout_s = info->timeout_s,
  };
  prv_copy_and_truncate(args.title, PEEK_WIDGET_TITLE_MAX_LEN, info->title);
  prv_copy_and_truncate(args.subtitle, PEEK_WIDGET_SUBTITLE_MAX_LEN, info->subtitle);
  return sys_peek_widget_publish(&args);
}

void peek_widget_withdraw(void) {
  sys_peek_widget_withdraw();
}
