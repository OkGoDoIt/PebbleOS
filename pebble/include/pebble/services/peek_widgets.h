/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <pbl/util/uuid.h>

#include <pebble/process_management/app_install_types.h>
#include <pebble/services/music.h>
#include <pebble/services/notifications/notifications.h>

//! Quick View widgets generalize the Timeline Quick View overlay into a contextual widget
//! surface at the bottom of the watchface. Sources (the timeline peek, now-playing music,
//! recent notifications, app-published widgets) publish their state to this arbiter, which
//! elects a single winner and drives the shared peek overlay in popups/timeline/peek.c.
//! The arbiter runs on Main; every entry point below is either Main-only or
//! explicitly marked safe from other tasks.

//! The source that owns the Quick View surface. Higher values outrank lower ones.
typedef enum PeekWidgetSource {
  PeekWidgetSource_None = 0,
  //! Now-playing music. Ambient, lowest priority.
  PeekWidgetSource_Music,
  //! A widget published by an installed app.
  PeekWidgetSource_App,
  //! The classic Timeline Quick View pin peek.
  PeekWidgetSource_Timeline,
  //! A recently arrived notification. Transient, highest priority.
  PeekWidgetSource_Notification,
} PeekWidgetSource;

//! Launch target for the widget currently on screen.
typedef struct PeekWidgetLaunch {
  AppInstallId app_id;
  uint32_t launch_code;
  //! The notification the widget is showing, for PeekWidgetSource_Notification, so the
  //! Notifications app can open that notification rather than its list. UUID_INVALID otherwise.
  Uuid notification_id;
} PeekWidgetLaunch;

//! Longest app-widget title and subtitle, in bytes of UTF-8 excluding the terminator.
#define PEEK_WIDGET_APP_TITLE_MAX_LEN    (32)
#define PEEK_WIDGET_APP_SUBTITLE_MAX_LEN (32)

//! Longest app-widget lifetime. Widgets published with timeout_s == 0 stay until they are
//! withdrawn, their app is uninstalled, or the watch reboots.
#define PEEK_WIDGET_APP_TIMEOUT_MAX_S (12 * 60 * 60)

//! Icon value meaning "use the publishing app's own icon", matching the app glance convention.
#define PEEK_WIDGET_APP_ICON_DEFAULT (0)

//! An app-published widget. Strings are copied.
typedef struct PeekWidgetAppPublish {
  Uuid owner;           //!< The publishing app's UUID
  uint32_t icon;        //!< The app's published media id; 0 uses the app's own icon
  const char *title;    //!< Required, truncated at PEEK_WIDGET_APP_TITLE_MAX_LEN
  const char *subtitle; //!< Optional, truncated at PEEK_WIDGET_APP_SUBTITLE_MAX_LEN
  uint32_t launch_code; //!< Returned by launch_get_args() on a widget launch
  uint16_t timeout_s;   //!< Seconds until the widget expires; 0 = until withdrawn
} PeekWidgetAppPublish;

#ifdef CONFIG_SERVICE_PEEK_WIDGETS

//! Initializes the arbiter. Called from the shell event loop after timeline_peek_init().
void peek_widgets_init(void);

//! Takes the timeline peek service's current state in place of the peek overlay. The timeline
//! content is recorded and displayed unless another source outranks it.
void peek_widgets_handle_timeline_peek_changed(void);

//! Tracks now-playing changes for the music widget.
//! @param value See music_event_value().
void peek_widgets_handle_media_event(PebbleMediaEventType type, uint8_t value);

//! Arms the notification widget when a notification arrives and clears it when the
//! notification is removed or acted upon.
void peek_widgets_handle_notification_event(const PebbleSysNotificationEvent *event);

//! Whether phone notifications alert as a vibration plus the notification widget instead of
//! the full-screen popup. True when the Show As pref asks for it and the widget can show; with
//! the notification widget disabled the popup stays, so a notification is never just a buzz.
//! The alerts filter, Quiet Time and per-app muting still decide whether a notification alerts
//! at all.
bool peek_widgets_notifications_replace_popup(void);

//! A full-screen notification popup timed out without the user touching it, so this
//! notification (the newest in it) may not have been seen. Shows it as the notification widget
//! when the style asks for a peek if missed.
void peek_widgets_handle_notification_missed(const Uuid *notification_id);

//! Starts the armed notification widget's display window when focus returns to the watchface.
void peek_widgets_handle_app_focus_changed(bool in_focus);

//! Notifies the arbiter that a watchface process started. Called from the peek overlay's
//! synchronous process-start hook; defers its work to a Main callback.
void peek_widgets_handle_watchface_started(void);

//! Re-evaluates the widget policies after a Quick View pref changed. Safe from any task.
void peek_widgets_handle_prefs_changed(void);

//! BACK pressed on the watchface.
//! @return true when a non-timeline widget consumed the dismissal.
bool peek_widgets_handle_dismiss(void);

//! Launch info for the widget currently on screen.
//! @return true when a non-timeline widget with a valid launch target is showing.
bool peek_widgets_get_launch(PeekWidgetLaunch *launch_out);

//! Publishes (or replaces) an app's widget. Safe from any task; the display update is
//! deferred to Main.
//! @return true when the widget was accepted.
bool peek_widgets_publish_app_widget(const PeekWidgetAppPublish *publish);

//! Withdraws an app's widget, if present. Safe from any task.
void peek_widgets_withdraw_app_widget(const Uuid *owner);

#else // CONFIG_SERVICE_PEEK_WIDGETS

static inline void peek_widgets_init(void) {
}
static inline void peek_widgets_handle_media_event(PebbleMediaEventType type, uint8_t value) {
}
static inline void peek_widgets_handle_notification_event(const PebbleSysNotificationEvent *event) {
}
static inline void peek_widgets_handle_app_focus_changed(bool in_focus) {
}
static inline void peek_widgets_handle_watchface_started(void) {
}
static inline void peek_widgets_handle_prefs_changed(void) {
}
static inline bool peek_widgets_handle_dismiss(void) {
  return false;
}
static inline bool peek_widgets_get_launch(PeekWidgetLaunch *launch_out) {
  return false;
}
static inline bool peek_widgets_publish_app_widget(const PeekWidgetAppPublish *publish) {
  return false;
}
static inline void peek_widgets_withdraw_app_widget(const Uuid *owner) {
}

#endif // CONFIG_SERVICE_PEEK_WIDGETS
