/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

// Shell Preferences
//
// These are preferences which must be available for querying across all shells
// and which must be implemented differently depending on the shell compiled in.
// Only preferences which are used by common services and kernel code meet these
// criteria.
//
// NEW PREFERENCES DO __NOT__ BELONG HERE WITHOUT A VERY GOOD REASON.

#include <pbl/util/uuid.h>
#include <pbl/wire/wire.h>

#include <pebble/applib/graphics/gtypes.h>
#include <pebble/core/pebble_tasks.h>
#include <pebble/process_management/app_install_types.h>
#include <pebble/shell/system_theme.h>

#if defined(CONFIG_APP_SCALING) && defined(CONFIG_PLATFORM_EMERY)
#define TIMELINE_PEEK_WATCHFACE_FIT_SUPPORTED 1
#else
#define TIMELINE_PEEK_WATCHFACE_FIT_SUPPORTED 0
#endif

// Published when a preference changes, with its key (a static null-terminated string) as data.
PBL_WIRE_CHANNEL_DECLARE(prefs_chan);

// The clock 12h/24h setting is required by services/clock.c.
bool shell_prefs_get_clock_24h_style(void);
void shell_prefs_set_clock_24h_style(bool is24h);

// The timezone source setting is required by services/clock.c.
// When the source is manual, we don't override our timezone with the phone's timezone info
bool shell_prefs_is_timezone_source_manual(void);
void shell_prefs_set_timezone_source_manual(bool manual);

// The time source setting is required by services/clock.c.
// When the source is manual, we don't override our time with the phone's time info
bool shell_prefs_is_time_source_manual(void);
void shell_prefs_set_time_source_manual(bool manual);

// The timezone id setting is required by services/clock.c.
// The automatic timezone id is what we get from the phone
int16_t shell_prefs_get_automatic_timezone_id(void);
void shell_prefs_set_automatic_timezone_id(int16_t timezone_id);

// Preferences for choosing the units that are displayed in various places in the UI
typedef enum UnitsDistance {
  UnitsDistance_KM,
  UnitsDistance_Miles,
  UnitsDistanceCount
} UnitsDistance;

UnitsDistance shell_prefs_get_units_distance(void);
void shell_prefs_set_units_distance(UnitsDistance newUnit);

// Wind has its own unit so the UK (metric, but mph wind) is expressible. FromDistance is the
// default, so a phone that never sets this follows the distance unit.
typedef enum UnitsWind {
  UnitsWind_FromDistance,
  UnitsWind_KmH,
  UnitsWind_Mph,
  UnitsWind_MetersPerSecond,
  UnitsWind_Knots,
  UnitsWindCount
} UnitsWind;

UnitsWind shell_prefs_get_units_wind(void);

// Temperature has its own unit so the UK (Celsius, but miles) is expressible. FromDistance is
// the default, so a phone that never sets this follows the distance unit.
typedef enum UnitsTemperature {
  UnitsTemperature_FromDistance,
  UnitsTemperature_Celsius,
  UnitsTemperature_Fahrenheit,
  UnitsTemperatureCount
} UnitsTemperature;

UnitsTemperature shell_prefs_get_units_temperature(void);

// The backlight preferences are required in all shells, but the settings are
// hardcoded when running PRF.

// The backlight behaviour enum value is used by the light service analytics.
// This type has been deprecated for any other use, replaced by the enabled
// and ambient_sensor_enabled booleans.
typedef enum BacklightBehaviour {
  BacklightBehaviour_On = 0,
  BacklightBehaviour_Off = 1,
  BacklightBehaviour_Auto = 2,
  NumBacklightBehaviours
} BacklightBehaviour;

bool backlight_is_enabled(void);
void backlight_set_enabled(bool enabled);

bool backlight_is_ambient_sensor_enabled(void);
void backlight_set_ambient_sensor_enabled(bool enabled);

#define DEFAULT_BACKLIGHT_TIMEOUT_MS 3000
uint32_t backlight_get_timeout_ms(void);
void backlight_set_timeout_ms(uint32_t timeout_ms);

uint8_t backlight_get_intensity(void);

void backlight_set_intensity(uint8_t intensity);

#ifdef CONFIG_BACKLIGHT_HAS_COLOR
// Packed 0x00RRGGBB. Matches the BACKLIGHT_COLOR_* constants in drivers/backlight.h.
uint32_t backlight_get_default_color(void);
void backlight_set_default_color(uint32_t rgb_color);

bool backlight_day_night_color_is_enabled(void);
void backlight_day_night_color_set_enabled(bool enabled);

uint32_t backlight_get_night_color(void);
void backlight_set_night_color(uint32_t rgb_color);

uint16_t backlight_get_sunrise_minute(void);
void backlight_set_sunrise_minute(uint16_t minute);

uint16_t backlight_get_sunset_minute(void);
void backlight_set_sunset_minute(uint16_t minute);
#endif

// The backlight motion enabled setting is used by the kernel event loop.
bool backlight_is_motion_enabled(void);
void backlight_set_motion_enabled(bool enable);

// The backlight touch wake setting is used by the kernel event loop to decide
// whether touch gestures wake the backlight, and if so which gesture (single
// tap or double tap).
typedef enum BacklightTouchWake {
  BacklightTouchWake_DoubleTap = 0,
  BacklightTouchWake_Tap = 1,
  BacklightTouchWake_Off = 2,
} BacklightTouchWake;

BacklightTouchWake backlight_get_touch_wake(void);
void backlight_set_touch_wake(BacklightTouchWake wake);

// Global touch input kill-switch. When false, the kernel touch service
// drops events at the source, powers the sensor down, and the applib
// touch_service_is_enabled() query returns false to apps.
bool touch_is_globally_enabled(void);
void touch_set_globally_enabled(bool enable);

// Touch-navigation sub-pref, ANDed with the master "Touch" kill switch above
// (touch_is_globally_enabled) for the SYSTEM experience: menus, notifications
// and the button bridge are active only while BOTH are on; with this off
// nothing system-side subscribes to touch. Only the wake-gesture pref, SDK
// raw-touch apps, and third-party apps that explicitly opted in via
// app_touch_navigation_enable() (they follow the master switch alone) still
// consume the sensor. Defaults to on, gated by the interaction session
// (touch_session_is_active). Toggling either pref runs the enable/disable
// transaction when the effective (ANDed) state changes and re-evaluates the
// running app's twin otherwise.
bool touch_navigation_menu_is_enabled(void);
void touch_set_navigation_menu_enabled(bool enable);

// Touch haptics: effects that answer touch gestures on menus (a tick as the
// selection moves, a soft vibration while a list is pulled past its end).
// Buttons never play them.
bool touch_haptics_is_enabled(void);
void touch_set_haptics_enabled(bool enable);

#ifdef CONFIG_DYNAMIC_BACKLIGHT
// Dynamic backlight: how aggressively brightness ramps with ambient light.
// Every mode keeps the same dim floor; the mode selects the lux level at
// which the ramp reaches the user's max intensity (Bright = earliest).
typedef enum BacklightDynamicMode {
  BacklightDynamicMode_Off = 0,
  BacklightDynamicMode_Bright = 1,
  BacklightDynamicMode_Standard = 2,
  BacklightDynamicMode_Dim = 3,
  BacklightDynamicModeCount,
} BacklightDynamicMode;

BacklightDynamicMode backlight_get_dynamic_mode(void);
void backlight_set_dynamic_mode(BacklightDynamicMode mode);
// Convenience: mode != Off
bool backlight_is_dynamic_intensity_enabled(void);
#endif

// Backlight presets bundle the ambient sensor, dynamic mode (where dynamic
// backlight is available) and intensity settings into one user-facing mode;
// Advanced exposes the settings individually. A stored preset only reports
// as active while the underlying settings still match its values, otherwise
// Advanced is reported.
typedef enum BacklightPreset {
  BacklightPreset_MaxBrightness = 0,
  BacklightPreset_Standard = 1,
  BacklightPreset_BatterySaver = 2,
  BacklightPreset_Advanced = 3,
  BacklightPresetCount,
} BacklightPreset;

BacklightPreset backlight_get_preset(void);
void backlight_set_preset(BacklightPreset preset);

// Motion sensitivity for accelerometer shake detection (0-100, lower = less sensitive)
// Only available on platforms with LSM6DSO (Asterix, Obelix)
uint8_t shell_prefs_get_motion_sensitivity(void);
void shell_prefs_set_motion_sensitivity(uint8_t sensitivity);

// The backlight ambient light threshold setting
uint32_t backlight_get_ambient_threshold(void);
void backlight_set_ambient_threshold(uint32_t threshold);

// Stationary mode will put the watch in a low power state. Disabling will
// prevent the watch from turning off any features.
bool shell_prefs_get_stationary_enabled(void);
void shell_prefs_set_stationary_enabled(bool enabled);

// The default worker setting is used by process_management.
AppInstallId worker_preferences_get_default_worker(void);
void worker_preferences_set_default_worker(AppInstallId id);

bool shell_prefs_get_language_english(void);
void shell_prefs_set_language_english(bool english);

typedef enum ShellLanguage {
  ShellLanguageInstalledPack = 0,
  ShellLanguageEnglish,
  ShellLanguagePack1,
  ShellLanguagePack2,
  ShellLanguagePack3,
  ShellLanguageCount,
} ShellLanguage;

// Pack slot zero keeps the legacy ShellLanguageInstalledPack value.
static inline ShellLanguage shell_language_for_pack_slot(uint8_t slot) {
  return slot == 0 ? ShellLanguageInstalledPack : (ShellLanguage)(ShellLanguagePack1 + slot - 1);
}

// English, which has no pack, maps to slot zero.
static inline uint8_t shell_language_pack_slot(ShellLanguage language) {
  return language >= ShellLanguagePack1 ? language - ShellLanguagePack1 + 1 : 0;
}

ShellLanguage shell_prefs_get_language(void);
uint32_t shell_prefs_get_language_resource_id(void);
void shell_prefs_set_language(ShellLanguage language);

uint8_t timeline_prefs_get_settings_opened(void);
void timeline_prefs_set_settings_opened(uint8_t version);
void timeline_peek_prefs_set_enabled(bool enabled);
bool timeline_peek_prefs_get_enabled(void);
void timeline_peek_prefs_set_before_time(uint16_t before_time_m);
uint16_t timeline_peek_prefs_get_before_time(void);
#if TIMELINE_PEEK_WATCHFACE_FIT_SUPPORTED
typedef enum TimelinePeekUnsupportedFaceMode {
  TimelinePeekUnsupportedFaceMode_None = 0,
  TimelinePeekUnsupportedFaceMode_SquishUp = 1,
  TimelinePeekUnsupportedFaceMode_ShiftUp = 2,
  TimelinePeekUnsupportedFaceModeCount,
} TimelinePeekUnsupportedFaceMode;

void timeline_peek_prefs_set_unsupported_face_mode(TimelinePeekUnsupportedFaceMode mode);
TimelinePeekUnsupportedFaceMode timeline_peek_prefs_get_unsupported_face_mode(void);
#endif

#ifdef CONFIG_SERVICE_PEEK_WIDGETS
// Quick View widget prefs. Local-only: deliberately not synced through Settings BlobDB, so the
// widget policies remain watch-side state with no official-app involvement.

typedef enum QuickViewMusicMode {
  QuickViewMusicMode_Disabled = 0,
  //! Show the music widget whenever something is playing.
  QuickViewMusicMode_WhilePlaying = 1,
  //! Show the music widget for the first few seconds of each track.
  QuickViewMusicMode_TrackStart = 2,
  QuickViewMusicModeCount,
} QuickViewMusicMode;

typedef enum QuickViewButtonMode {
  QuickViewButtonMode_Disabled = 0,
  //! DOWN launches the widget's app while a widget is showing.
  QuickViewButtonMode_Press = 1,
  //! DOWN twice launches the widget's app; a single press keeps its normal action.
  QuickViewButtonMode_DoublePress = 2,
  //! Holding DOWN launches the widget's app; a single press keeps its normal action.
  QuickViewButtonMode_Hold = 3,
  QuickViewButtonModeCount,
} QuickViewButtonMode;

//! How phone notifications that alert (pass the Alerts filter and Quiet Time) are presented.
//! Calls, reminders and alarms keep their full-screen UI either way. Notifications those filters
//! mute are covered by quick_view_prefs_get_notif_muted_enabled() instead.
typedef enum QuickViewNotifStyle {
  //! The full-screen popup; if it times out untouched, the newest notification in it stays as
  //! the Quick View notification widget. A popup the user closed, scrolled or acted on was
  //! seen, so it leaves nothing behind. Value 0 is also upstream's stored default.
  QuickViewNotifStyle_FullScreenPeekIfMissed = 0,
  //! A vibration and the Quick View notification widget, with no popup.
  QuickViewNotifStyle_Peek = 1,
  //! The full-screen popup only.
  QuickViewNotifStyle_FullScreen = 2,
  QuickViewNotifStyleCount,
} QuickViewNotifStyle;

//! The color of the Quick View card. Only Pebble Round 2 shows Quick View as a card.
typedef enum QuickViewColor {
  //! Filled with the watchface's accent color.
  QuickViewColor_Solid = 0,
  //! Filled with the watchface's background color, with a line of its accent color along the edge.
  QuickViewColor_Line = 1,
  QuickViewColor_Light = 2,
  QuickViewColor_Dark = 3,
  QuickViewColorCount,
} QuickViewColor;

//! Sentinel notif-seconds value: the notification widget stays until dismissed.
#define QUICK_VIEW_NOTIF_SECONDS_PERSISTENT ((uint16_t)0xFFFF)
#define QUICK_VIEW_NOTIF_SECONDS_DEFAULT    ((uint16_t)15)

QuickViewMusicMode quick_view_prefs_get_music_mode(void);
void quick_view_prefs_set_music_mode(QuickViewMusicMode mode);
//! 0 disables the notification widget; QUICK_VIEW_NOTIF_SECONDS_PERSISTENT keeps it until
//! dismissed; otherwise the widget shows for this many seconds once the watchface is visible.
uint16_t quick_view_prefs_get_notif_seconds(void);
void quick_view_prefs_set_notif_seconds(uint16_t seconds);
//! When enabled, the notification widget also shows, silently, for notifications the Alerts
//! filter, Quiet Time ("Hide") or low power muted. Independent of the style, which only covers
//! notifications that alert.
bool quick_view_prefs_get_notif_muted_enabled(void);
void quick_view_prefs_set_notif_muted_enabled(bool enabled);
//! The stored choice. peek_widgets_notifications_replace_popup() says whether it is in effect.
QuickViewNotifStyle quick_view_prefs_get_notif_style(void);
void quick_view_prefs_set_notif_style(QuickViewNotifStyle style);
bool quick_view_prefs_get_apps_enabled(void);
void quick_view_prefs_set_apps_enabled(bool enabled);
QuickViewButtonMode quick_view_prefs_get_button_mode(void);
void quick_view_prefs_set_button_mode(QuickViewButtonMode mode);
QuickViewColor quick_view_prefs_get_color(void);
void quick_view_prefs_set_color(QuickViewColor color);
#endif

bool shell_prefs_can_coredump_on_request(void);
void shell_prefs_set_coredump_on_request(bool enabled);

// When enabled, accel shake detection logs are emitted at INFO level instead of DEBUG.
bool shell_prefs_get_accel_shake_log_info_enabled(void);
void shell_prefs_set_accel_shake_log_info_enabled(bool enabled);

// When enabled, vibration pattern logs are emitted at INFO level instead of DEBUG.
bool shell_prefs_get_vibe_log_info_enabled(void);
void shell_prefs_set_vibe_log_info_enabled(bool enabled);

// One-time migration flag: set to true once we have force-compacted every
// growable settings DB at boot. Devices that pre-date the growable-files
// change still have full-size settings files and only shrink to fit after
// this migration runs.
bool shell_prefs_get_settings_dbs_compacted_v1(void);
void shell_prefs_set_settings_dbs_compacted_v1(bool done);

// Local-only opt-in for the watch-hosted Audio Companion service. This pref is
// intentionally not synced through Settings BlobDB; the official phone app must
// not learn about or control background audio.
bool shell_prefs_get_audio_companion_enabled(void);
void shell_prefs_set_audio_companion_enabled(bool enabled);
bool shell_prefs_get_audio_companion_pause_stationary_enabled(void);
void shell_prefs_set_audio_companion_pause_stationary_enabled(bool enabled);
bool shell_prefs_get_audio_companion_pause_low_power_enabled(void);
void shell_prefs_set_audio_companion_pause_low_power_enabled(bool enabled);
bool shell_prefs_get_audio_companion_silence_suppression_enabled(void);
void shell_prefs_set_audio_companion_silence_suppression_enabled(bool enabled);
uint8_t shell_prefs_get_audio_companion_silence_mode(void);
void shell_prefs_set_audio_companion_silence_mode(uint8_t mode);

#ifdef CONFIG_APP_SCALING
// Legacy app rendering mode - whether to use bezel or scaling for legacy apps
typedef enum LegacyAppRenderMode {
  LegacyAppRenderMode_Bezel = 0,           // Center with black bezel (original behavior)
  LegacyAppRenderMode_ScalingNearest = 1,  // Scale to fill screen (nearest-neighbor)
  LegacyAppRenderMode_ScalingBilinear = 2, // Scale to fill screen (bilinear)
  LegacyAppRenderModeCount
} LegacyAppRenderMode;

LegacyAppRenderMode shell_prefs_get_legacy_app_render_mode(void);
void shell_prefs_set_legacy_app_render_mode(LegacyAppRenderMode mode);
#endif

#ifdef CONFIG_ORIENTATION_MANAGER
bool display_orientation_is_left(void);
void display_orientation_set_left(bool left);
#endif

GColor shell_prefs_get_theme_highlight_color(void);
void shell_prefs_set_theme_highlight_color(GColor color);

bool shell_prefs_get_menu_scroll_wrap_around_enable(void);
void shell_prefs_set_menu_scroll_wrap_around_enable(bool enable);

typedef enum MenuScrollVibeBehavior {
  MenuScrollNoVibe,
  MenuScrollVibeOnWrapAround,
  MenuScrollVibeOnLocked,
  MenuScrollVibeBehaviorsCount,
} MenuScrollVibeBehavior;

MenuScrollVibeBehavior shell_prefs_get_menu_scroll_vibe_behavior(void);

bool shell_prefs_get_music_show_volume_controls(void);

bool shell_prefs_get_music_show_progress_bar(void);

bool shell_prefs_get_music_show_album_art(void);

typedef struct DarkModeSchedule {
  uint8_t from_hour;
  uint8_t from_minute;
  uint8_t to_hour;
  uint8_t to_minute;
} DarkModeSchedule;

typedef enum DarkMode {
  DarkModeOff = 0,
  DarkModeOn = 1,
  DarkModeScheduled = 2, // Follows the configured start/end time schedule
  DarkModeCount
} DarkMode;

DarkMode shell_prefs_get_dark_mode(void);
void shell_prefs_set_dark_mode(DarkMode mode);

void shell_prefs_get_dark_mode_schedule(DarkModeSchedule *schedule_out);
void shell_prefs_set_dark_mode_schedule(const DarkModeSchedule *schedule);
