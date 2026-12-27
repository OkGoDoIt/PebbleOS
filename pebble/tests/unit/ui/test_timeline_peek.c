/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>

#include <pbl/util/buffer.h>
#include <pbl/util/hash.h>
#include <pbl/util/math.h>
#include <pbl/util/size.h>
#include <pbl/util/trig.h>

#include <pbl_test.h>
#include <pebble/applib/graphics/context.h>
#include <pebble/applib/graphics/framebuffer.h>
#include <pebble/applib/graphics/graphics.h>
#include <pebble/graphics/draw/bitblt.h>
#include <pebble/graphics/draw/raw_image.h>
#include <pebble/graphics/ui/text_layer.h>
#include <pebble/graphics/ui/window_private.h>
#include <pebble/resource/resource.h>
#include <pebble/services/evented_timer.h>
#include <pebble/services/music.h>
#include <pebble/services/timeline/attribute.h>
#include <pebble/services/timeline/item.h>
#include <pebble/services/timeline/timeline_resources.h>
#include <pebble/shell/prefs.h>
#include <pebble/ui/app_window_stack.h>
#include <popups/timeline/peek.h>
#include <popups/timeline/peek_card.h>
#include <resource/resource_ids.auto.h>

// Fakes
/////////////////////

#include <pbl/util/units.h>

#include <fake_pfs.h>
#include <fake_rtc.h>
#include <fake_spi_flash.h>
#include <pebble/services/time.h>
#include <services/clock/tz_storage.h>
#include <support/fixtures/load_test_resources.h>
#include <support/fixtures/screen_grid.h>

void clock_get_until_time(char *buffer, int buf_size, time_t timestamp, int max_relative_hrs) {
  snprintf(buffer, buf_size, "In 5 minutes");
}

// Stubs
/////////////////////

// Helper Functions
/////////////////////

#include <graphics/test_graphics.h>
#include <graphics/util.h>

static GTextContext s_ctx;

GContext *graphics_context_get_current_context(void) {
  return &s_ctx.gcontext;
}

static bool s_is_watchface_running;

bool app_manager_is_watchface_running(void) {
  return s_is_watchface_running;
}

#ifdef CONFIG_SERVICE_PEEK_WIDGETS
// Quick View widget arbiter stubs
void peek_widgets_handle_prefs_changed(void) {
}

void peek_widgets_handle_watchface_started(void) {
}

static uint32_t s_music_pos_ms;
static uint32_t s_music_length_ms;

bool music_is_progress_reporting_supported(void) {
  return true;
}

void music_get_pos(uint32_t *track_pos_ms, uint32_t *track_length_ms) {
  *track_pos_ms = s_music_pos_ms;
  *track_length_ms = s_music_length_ms;
}

static uint16_t s_notif_seconds = QUICK_VIEW_NOTIF_SECONDS_DEFAULT;

uint16_t quick_view_prefs_get_notif_seconds(void) {
  return s_notif_seconds;
}

#if TIMELINE_PEEK_CARD_SUPPORTED
static QuickViewColor s_card_color;

QuickViewColor quick_view_prefs_get_color(void) {
  return s_card_color;
}

static const GBitmap *s_cover;

const GBitmap *music_cover_lock(void) {
  return s_cover;
}

void music_cover_unlock(void) {
}

static EventedTimerCallback s_settle_callback;

EventedTimerID evented_timer_register(uint32_t timeout_ms, bool repeating,
                                      EventedTimerCallback callback, void *callback_data) {
  s_settle_callback = callback;
  return 1;
}

void evented_timer_cancel(EventedTimerID timer) {
  s_settle_callback = nullptr;
}

//! What the watchface drew.
static GBitmap *s_face_bitmap;

GBitmap compositor_get_app_framebuffer_as_bitmap(void) {
  return *s_face_bitmap;
}
#endif
#endif

// Setup and Teardown
////////////////////////////////////

static FrameBuffer s_fb;

static GBitmap *s_dest_bitmap;

PBL_TEST_SETUP(timeline_peek) {
  // Setup time
  TimezoneInfo tz_info = {
    .tm_zone = "UTC",
  };
  time_util_update_timezone(&tz_info, 0, 0);
  tz_storage_save(&tz_info);
  pbl_realtime_set(PBL_SEC_PER_DAY);

  // We start time out at 5pm on Jan 1, 2015 for all of these tests
  struct pbl_tm time_tm = {
    // Thursday, Jan 1, 2015, 5pm
    .tm_hour = 17,
    .tm_mday = 1,
    .tm_year = 115
  };

  const time_t utc_sec = pbl_mktime(&time_tm);
  fake_rtc_init(0 /* initial_ticks */, utc_sec);

  // Setup graphics context
  framebuffer_init(&s_fb, &DISP_FRAME.size);
  framebuffer_clear(&s_fb);
  graphics_text_context_init(&s_ctx, &s_fb, GContextInitializationMode_App);
  s_app_state_get_graphics_context = &s_ctx.gcontext;

  // Setup resources
  fake_spi_flash_init(0 /* offset */, 0x1000000 /* length */);
  fake_pfs_mount();
  pbl_fs_format("/");
  load_resource_fixture_in_flash(RESOURCES_FIXTURE_PATH, SYSTEM_RESOURCES_FIXTURE_NAME,
                                 false /* is_next */);
  resource_init();

  // Initialize peek
  s_is_watchface_running = true;
  s_notif_seconds = QUICK_VIEW_NOTIF_SECONDS_DEFAULT;
  s_music_pos_ms = 0;
  s_music_length_ms = 0;
#if TIMELINE_PEEK_CARD_SUPPORTED
  s_card_color = QuickViewColor_Solid;
  s_cover = nullptr;
  s_settle_callback = nullptr;
#endif
  timeline_peek_init();
}

PBL_TEST_TEARDOWN(timeline_peek) {
  system_theme_set_content_size(PreferredContentSizeDefault);
}

// Helpers
//////////////////////

static void prv_render_layer(Layer *layer, const GRect *box, bool use_screen) {
  gbitmap_destroy(s_dest_bitmap);

  const GRect *drawing_box = use_screen ? &DISP_FRAME : box;
  const GSize bitmap_size = drawing_box->size;
  s_dest_bitmap = gbitmap_create_blank(bitmap_size, GBITMAP_NATIVE_FORMAT);

  s_ctx.gcontext.dest_bitmap = *s_dest_bitmap;
  s_ctx.gcontext.draw_state.clip_box.size = bitmap_size;
  s_ctx.gcontext.draw_state.drawing_box = *drawing_box;

  layer_render_tree(layer, &s_ctx.gcontext);

  if (use_screen) {
    GBitmap *screen_bitmap = s_dest_bitmap;
    screen_bitmap->bounds = (GRect){gpoint_neg(box->origin), box->size};
    s_dest_bitmap =
        gbitmap_create_blank(box->size, PBL_IF_COLOR_ELSE(GBitmapFormat8Bit, GBitmapFormat1Bit));
    bitblt_bitmap_into_bitmap(s_dest_bitmap, screen_bitmap, GPointZero, GCompOpAssign, GColorClear);
    gbitmap_destroy(screen_bitmap);
  }
}

typedef struct TimelinePeekItemConfig {
  time_t timestamp;
  const char *title;
  const char *subtitle;
  TimelineResourceId icon;
  int num_concurrent;
} TimelinePeekItemConfig;

static TimelineItem *prv_set_timeline_item(const TimelinePeekItemConfig *config, bool animated) {
  TimelineItem *item = nullptr;
  const time_t now = pbl_realtime();
  const time_t timestamp = config ? (config->timestamp ?: now) : now;
  if (config) {
    AttributeList list;
    attribute_list_init_list(3 /* num_attributes */, &list);
    attribute_list_add_cstring(&list, AttributeIdTitle, config->title);
    if (config->subtitle) {
      attribute_list_add_cstring(&list, AttributeIdSubtitle, config->subtitle);
    }
    attribute_list_add_uint32(&list, AttributeIdIconPin, config->icon);
    item = timeline_item_create_with_attributes(timestamp, PBL_MIN_PER_HOUR, TimelineItemTypePin,
                                                LayoutIdGeneric, &list, nullptr);
    attribute_list_destroy_list(&list);
  }
  timeline_peek_set_item(item, timestamp >= now, config ? config->num_concurrent : 0,
                         false /* first */, animated);
  return item;
}

static void prv_render_timeline_peek(const TimelinePeekItemConfig *config) {
  TimelineItem *item = prv_set_timeline_item(config, false /* animated */);
  // Force timeline peek to be visible
  timeline_peek_set_visible(true, false /* animated */);

  TimelinePeek *peek = timeline_peek_get_peek();
  const Layer *layer = &peek->layout_layer;
  // For text flow, the whole screen is needed. Render the screen, then reduce to the layer.
  const bool use_screen = PBL_IF_ROUND_ELSE(true, false);
  prv_render_layer(&peek->window.layer,
                   &(GRect){gpoint_neg(layer->frame.origin), layer->frame.size}, use_screen);

  timeline_item_destroy(item);
}

// Visual Layout Tests
//////////////////////

PBL_TEST(timeline_peek, peek) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .title = "CoreUX Design x Eng",
    .subtitle = "ConfRM-Missile Command",
    .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR,
    .num_concurrent = 0,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

PBL_TEST(timeline_peek, peek_newline) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .title = "NY 3\nSF 12",
    .subtitle = "Bottom of\nthe 9th",
    .icon = TIMELINE_RESOURCE_TIMELINE_BASEBALL,
    .num_concurrent = 1,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

PBL_TEST(timeline_peek, peek_title_only_newline) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .title = "NY 3\nSF 12",
    .icon = TIMELINE_RESOURCE_TIMELINE_BASEBALL,
    .num_concurrent = 1,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

PBL_TEST(timeline_peek, peek_concurrent_1) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .title = "NY 3 - SF 12",
    .subtitle = "Bottom of the 9th",
    .icon = TIMELINE_RESOURCE_TIMELINE_BASEBALL,
    .num_concurrent = 1,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

PBL_TEST(timeline_peek, peek_concurrent_2) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .title = "Stock for party 🍺",
    .subtitle = "Pebble Pad on Park",
    .icon = TIMELINE_RESOURCE_NOTIFICATION_REMINDER,
    .num_concurrent = 2,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

PBL_TEST(timeline_peek, peek_concurrent_2_max) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .title = ":parrot: :parrot:",
    .subtitle = ":parrot: :parrot: :parrot:",
    .icon = TIMELINE_RESOURCE_GENERIC_CONFIRMATION,
    .num_concurrent = 3,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

PBL_TEST(timeline_peek, peek_title_only) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .title = "Trash up the Place 🔥",
    .icon = TIMELINE_RESOURCE_TIDE_IS_HIGH,
    .num_concurrent = 0,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

PBL_TEST(timeline_peek, peek_title_only_concurrent_1) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .title = "No Watch No Life",
    .icon = TIMELINE_RESOURCE_DAY_SEPARATOR,
    .num_concurrent = 1,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

PBL_TEST(timeline_peek, peek_title_only_concurrent_2) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .title = "OMG I think the text fits!",
    .icon = TIMELINE_RESOURCE_GENERIC_WARNING,
    .num_concurrent = 2,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

PBL_TEST(timeline_peek, peek_in_5_minutes) {
  prv_render_timeline_peek(&(TimelinePeekItemConfig){
    .timestamp = pbl_realtime() + (5 * PBL_SEC_PER_MIN),
    .title = "Stock for party 🍺",
    .subtitle = "Pebble Pad on Park",
    .icon = TIMELINE_RESOURCE_NOTIFICATION_REMINDER,
    .num_concurrent = 2,
  });
  pbl_test_check(gbitmap_pbi_eq(s_dest_bitmap, TEST_PBI_FILE));
}

// Content Size Tests
//////////////////////

static const TimelinePeekItemConfig s_content_size_items[] = {
  {
    .title = "CoreUX Design x Eng",
    .subtitle = "ConfRM-Missile Command",
    .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR,
  },
  {
    .title = "OMG I think the text fits!",
    .icon = TIMELINE_RESOURCE_GENERIC_WARNING,
    .num_concurrent = 2,
  },
};

//! Renders the whole screen with the peek in place
static void prv_render_timeline_peek_screen(const TimelinePeekItemConfig *config) {
  TimelineItem *item = prv_set_timeline_item(config, false /* animated */);
  timeline_peek_set_visible(true, false /* animated */);
  prv_render_layer(&timeline_peek_get_peek()->window.layer, &DISP_FRAME, false /* use_screen */);
  timeline_item_destroy(item);
}

PBL_TEST(timeline_peek, content_sizes) {
  ScreenGrid grid;
  screen_grid_init(&grid, PBL_ARRAY_SIZE(s_content_size_items));
  for (PreferredContentSize size = grid.first_size; size <= grid.last_size; size++) {
    system_theme_set_content_size(size);
    for (size_t row = 0; row < PBL_ARRAY_SIZE(s_content_size_items); row++) {
      prv_render_timeline_peek_screen(&s_content_size_items[row]);
      screen_grid_add(&grid, &s_ctx.gcontext, size, row);
    }
  }
  screen_grid_check(&grid, TEST_PBI_FILE);
}

// Visibility Tests
//////////////////////

PBL_TEST(timeline_peek, peek_visibility) {
  prv_set_timeline_item(nullptr, false /* animated */);
  TimelinePeek *peek = timeline_peek_get_peek();
  const Layer *layer = &peek->layout_layer;
  // Normally it is animated, but for this unit test, we don't request `animated`
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);

  // Peek service shows the peek UI. Not animated for this unit test.
  prv_set_timeline_item(
      &(TimelinePeekItemConfig){
        .title = "CoreUX Design x Eng",
        .subtitle = "ConfRM-Missile Command",
        .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR,
        .num_concurrent = 0,
      },
      false /* animated */);
  // Peek should now be on-screen.
  pbl_test_assert(layer->frame.origin.y < PBL_DISPLAY_HEIGHT);

  // Peek service hides the peek UI. Not animated for this unit test.
  prv_set_timeline_item(nullptr, false /* animated */);
  // Peek should now be off-screen.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);
}

PBL_TEST(timeline_peek, peek_visible_to_hidden_outside_of_watchface) {
  TimelineItem *item = prv_set_timeline_item(
      &(TimelinePeekItemConfig){
        .title = "CoreUX Design x Eng",
        .subtitle = "ConfRM-Missile Command",
        .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR,
        .num_concurrent = 0,
      },
      false /* animated */);
  TimelinePeek *peek = timeline_peek_get_peek();
  const Layer *layer = &peek->layout_layer;
  // Normally it is animated, but for this unit test, we don't request `animated`
  pbl_test_assert(layer->frame.origin.y < PBL_DISPLAY_HEIGHT);

  // Transition away from the watchface
  s_is_watchface_running = false;
  timeline_peek_set_visible(false, false /* animated */);
  // For simplicity, the implementation also moves the layer even though it is not necessary.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);

  // Peek service hides the peek UI using the animated code path.
  prv_set_timeline_item(nullptr, true /* animated */);
  // This time we set the item to NULL, not just request invisibility. Since we're not in the
  // watchface, even though `animated` was requested, it should immediately move the position.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);

  // Transition back to the watchface
  s_is_watchface_running = true;
  timeline_peek_set_visible(true, false /* animated */);
  // Peek should be visible again, but it should still be off-screen.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);
  timeline_item_destroy(item);
}

PBL_TEST(timeline_peek, peek_hidden_to_visible_outside_of_watchface) {
  prv_set_timeline_item(nullptr, false /* animated */);
  TimelinePeek *peek = timeline_peek_get_peek();
  const Layer *layer = &peek->layout_layer;
  // Normally it is animated, but for this unit test, we don't request `animated`
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);

  // Transition away from the watchface
  s_is_watchface_running = false;
  timeline_peek_set_visible(false, false /* animated */);
  // For simplicity, the implementation also moves the layer even though it is not necessary.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);

  // Peek service shows the peek UI using the animated code path.
  TimelineItem *item = prv_set_timeline_item(
      &(TimelinePeekItemConfig){
        .title = "CoreUX Design x Eng",
        .subtitle = "ConfRM-Missile Command",
        .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR,
        .num_concurrent = 0,
      },
      true /* animated */);
  // Since we're not in the watchface, the peek remains off-screen.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);

  // Transition back to the watchface
  s_is_watchface_running = true;
  timeline_peek_set_visible(true, false /* animated */);
  // Peek should be visible again and now on-screen.
  pbl_test_assert(layer->frame.origin.y < PBL_DISPLAY_HEIGHT);
  timeline_item_destroy(item);
}

PBL_TEST(timeline_peek, peek_visible_leaving_and_entering_watchface) {
  TimelineItem *item = prv_set_timeline_item(
      &(TimelinePeekItemConfig){
        .title = "CoreUX Design x Eng",
        .subtitle = "ConfRM-Missile Command",
        .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR,
        .num_concurrent = 0,
      },
      false /* animated */);
  TimelinePeek *peek = timeline_peek_get_peek();
  const Layer *layer = &peek->layout_layer;
  // Normally it is animated, but for this unit test, we don't request `animated`
  pbl_test_assert(layer->frame.origin.y < PBL_DISPLAY_HEIGHT);

  // Transition away from the watchface
  s_is_watchface_running = false;
  timeline_peek_set_visible(false, false /* animated */);
  // For simplicity, the implementation also moves the layer even though it is not necessary.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);

  // Transition back to the watchface
  s_is_watchface_running = true;
  timeline_peek_set_visible(true, false /* animated */);
  // Peek should be visible again and on-screen.
  pbl_test_assert(layer->frame.origin.y < PBL_DISPLAY_HEIGHT);
  timeline_item_destroy(item);
}

PBL_TEST(timeline_peek, peek_hidden_leaving_and_entering_watchface) {
  prv_set_timeline_item(nullptr, true /* animated */);
  TimelinePeek *peek = timeline_peek_get_peek();
  const Layer *layer = &peek->layout_layer;
  // Peek should be off-screen.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);

  // Transition away from the watchface
  s_is_watchface_running = false;
  timeline_peek_set_visible(false, false /* animated */);
  // Peek should be hidden and off-screen.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);

  // Transition back to the watchface
  s_is_watchface_running = true;
  timeline_peek_set_visible(true, false /* animated */);
  // Peek should be visible again, but it should still be off-screen.
  pbl_test_assert(layer->frame.origin.y >= PBL_DISPLAY_HEIGHT);
}

#ifdef CONFIG_SERVICE_PEEK_WIDGETS
// Quick View widgets
//////////////////////

static TimelineItem *prv_create_widget_item(const char *title, const char *subtitle) {
  AttributeList list;
  attribute_list_init_list(3 /* num_attributes */, &list);
  attribute_list_add_cstring(&list, AttributeIdTitle, title);
  if (subtitle) {
    attribute_list_add_cstring(&list, AttributeIdSubtitle, subtitle);
  }
  attribute_list_add_uint32(&list, AttributeIdIconTiny, TIMELINE_RESOURCE_AUDIO_CASSETTE);
  TimelineItem *item = timeline_item_create_with_attributes(
      pbl_realtime(), 0 /* duration */, TimelineItemTypePin, LayoutIdGeneric, &list, NULL);
  attribute_list_destroy_list(&list);
  return item;
}

PBL_TEST(timeline_peek, widget_item_source_and_guards) {
  TimelineItem *item = prv_create_widget_item("Radio Song", "The Sample Band");
  timeline_peek_set_widget_item(PeekWidgetSource_Music, item, NULL /* icon_override */,
                                false /* animated */);
  timeline_item_destroy(item);

  TimelinePeek *peek = timeline_peek_get_peek();
  // Widget content shows just like timeline content.
  pbl_test_assert(peek->layout_layer.frame.origin.y < PBL_DISPLAY_HEIGHT);
  pbl_test_assert_eq(timeline_peek_get_source(), PeekWidgetSource_Music);

  // Widget items are synthetic, so no pin id is ever reported.
  TimelineItemId item_id;
  timeline_peek_get_item_id(&item_id);
  pbl_test_assert(uuid_is_invalid(&item_id));

  // Widget dismissal is the arbiter's job; the pin_db path must not run.
  timeline_peek_dismiss();
  pbl_test_assert_eq(timeline_peek_get_source(), PeekWidgetSource_Music);

  // Timeline content reports its pin id again.
  TimelineItem *pin = prv_set_timeline_item(
      &(TimelinePeekItemConfig){
        .title = "CoreUX Design x Eng",
        .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR,
      },
      false /* animated */);
  pbl_test_assert_eq(timeline_peek_get_source(), PeekWidgetSource_Timeline);
  timeline_peek_get_item_id(&item_id);
  pbl_test_assert(uuid_equal(&item_id, &pin->header.id));
  timeline_item_destroy(pin);
}

PBL_TEST(timeline_peek, widget_visible_while_timeline_disabled) {
  TimelinePeek *peek = timeline_peek_get_peek();
  peek->enabled = false;

  // Timeline content honors the Timeline Quick View toggle.
  TimelineItem *pin = prv_set_timeline_item(
      &(TimelinePeekItemConfig){
        .title = "CoreUX Design x Eng",
        .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR,
      },
      false /* animated */);
  pbl_test_assert(peek->layout_layer.frame.origin.y >= PBL_DISPLAY_HEIGHT);
  timeline_item_destroy(pin);

  // Widget content has its own prefs and shows regardless.
  TimelineItem *item = prv_create_widget_item("Radio Song", "The Sample Band");
  timeline_peek_set_widget_item(PeekWidgetSource_Music, item, NULL /* icon_override */,
                                false /* animated */);
  timeline_item_destroy(item);
  pbl_test_assert(peek->layout_layer.frame.origin.y < PBL_DISPLAY_HEIGHT);
}

PBL_TEST(timeline_peek, widget_icon_override_wins) {
  TimelinePeek *peek = timeline_peek_get_peek();

  // Without an override the item's own icon attribute is resolved as a timeline resource.
  TimelineItem *item = prv_create_widget_item("Radio Song", "The Sample Band");
  timeline_peek_set_widget_item(PeekWidgetSource_Music, item, NULL /* icon_override */,
                                false /* animated */);
  const AppResourceInfo resolved = peek->peek_layout->timeline_layout->icon_res_info;
  pbl_test_assert(resolved.res_id != RESOURCE_ID_INVALID);

  // An override names an already-resolved resource - an app's own icon lives in the app's
  // bank and has no timeline resource id - and is used as-is.
  const AppResourceInfo override = {
    .res_app_num = 7,
    .res_id = RESOURCE_ID_MENU_LAYER_GENERIC_WATCHAPP_ICON,
  };
  timeline_peek_set_widget_item(PeekWidgetSource_App, item, &override, false /* animated */);
  timeline_item_destroy(item);

  const AppResourceInfo used = peek->peek_layout->timeline_layout->icon_res_info;
  pbl_test_assert_eq(used.res_app_num, override.res_app_num);
  pbl_test_assert_eq(used.res_id, override.res_id);
}
#endif // CONFIG_SERVICE_PEEK_WIDGETS

#if TIMELINE_PEEK_CARD_SUPPORTED
// Card
//////////////////////

typedef struct CardConfig {
  PeekWidgetSource source;
  const char *title;
  const char *body;
  TimelineResourceId icon;
  GColor badge_color;
  bool settled;
} CardConfig;

typedef struct FaceConfig {
  GColor background;
  GColor accent;
} FaceConfig;

static const FaceConfig s_dark_face = {{.argb = GColorBlackARGB8}, {.argb = GColorPictonBlueARGB8}};

static void prv_set_card(const CardConfig *config) {
  AttributeList list = {};
  attribute_list_add_cstring(&list, AttributeIdTitle, config->title);
  if (config->body) {
    attribute_list_add_cstring(&list, AttributeIdSubtitle, config->body);
  }
  attribute_list_add_uint32(&list, AttributeIdIconTiny, config->icon);
  if (!gcolor_is_invisible(config->badge_color)) {
    attribute_list_add_uint8(&list, AttributeIdBgColor, config->badge_color.argb);
  }
  TimelineItem *item = timeline_item_create_with_attributes(
      pbl_realtime(), 0 /* duration */, TimelineItemTypePin, LayoutIdGeneric, &list, nullptr);
  attribute_list_destroy_list(&list);
  if (config->source == PeekWidgetSource_Timeline) {
    timeline_peek_set_item(item, true /* started */, 0 /* num_concurrent */, false /* first */,
                           false /* animated */);
  } else {
    timeline_peek_set_widget_item(config->source, item, nullptr /* icon_override */,
                                  false /* animated */);
  }
  timeline_item_destroy(item);
  if (config->settled && s_settle_callback) {
    s_settle_callback(nullptr);
    // The settling is an animation, which the test ends right away
    timeline_peek_set_visible(true, false /* animated */);
  }
}

static int16_t prv_get_card_y(void) {
  return timeline_peek_get_origin_y();
}

//! Draws a face: its background with a band of its accent color.
static GBitmap *prv_create_face(const FaceConfig *face) {
  GBitmap *bitmap = gbitmap_create_blank(DISP_FRAME.size, GBITMAP_NATIVE_FORMAT);
  s_ctx.gcontext.dest_bitmap = *bitmap;
  s_ctx.gcontext.draw_state.clip_box = DISP_FRAME;
  s_ctx.gcontext.draw_state.drawing_box = DISP_FRAME;
  graphics_context_set_fill_color(&s_ctx.gcontext, face->background);
  graphics_fill_rect(&s_ctx.gcontext, &DISP_FRAME);
  graphics_context_set_fill_color(&s_ctx.gcontext, face->accent);
  graphics_fill_rect(&s_ctx.gcontext, &GRect(0, 90, PBL_DISPLAY_WIDTH, 20));
  return bitmap;
}

//! Draws the peek over a face, into the given column and row of a sheet.
//! @param y Where the card is, as if it was moving, 0 for where it belongs
static void prv_draw_card(GBitmap *sheet, int column, int row, const FaceConfig *face, int16_t y) {
  // Colors are kept only while the face is running
  timeline_peek_handle_process_start();
  if (y) {
    timeline_peek_get_peek()->layout_layer.frame.origin.y = y;
  }
  s_face_bitmap = prv_create_face(face);
  timeline_peek_handle_app_frame();
  layer_render_tree(&timeline_peek_get_peek()->window.layer, &s_ctx.gcontext);
  for (int16_t y = 0; y < PBL_DISPLAY_HEIGHT; y++) {
    const GBitmapDataRowInfo info = gbitmap_get_data_row_info(s_face_bitmap, y);
    memcpy((uint8_t *)sheet->addr + (((row * PBL_DISPLAY_HEIGHT) + y) * sheet->row_size_bytes) +
               (column * PBL_DISPLAY_WIDTH) + info.min_x,
           info.data + info.min_x, info.max_x - info.min_x + 1);
  }
  gbitmap_destroy(s_face_bitmap);
  s_face_bitmap = nullptr;
}

static GBitmap *prv_create_sheet(int columns, int rows) {
  GBitmap *sheet = gbitmap_create_blank(
      GSize(columns * PBL_DISPLAY_WIDTH, rows * PBL_DISPLAY_HEIGHT), GBitmapFormat8Bit);
  memset(sheet->addr, GColorLightGrayARGB8, sheet->row_size_bytes * sheet->bounds.size.h);
  return sheet;
}

#define MESSAGE_TWO_LINES                                                                   \
  {                                                                                         \
    .source = PeekWidgetSource_Notification, .title = "Dana Reyes",                         \
    .body = "Running ten minutes late, grab us a table by the window if you can?",          \
    .icon = TIMELINE_RESOURCE_GENERIC_SMS, .badge_color = {.argb = GColorIslamicGreenARGB8} \
  }
#define MUSIC                                                                                  \
  {                                                                                            \
    .source = PeekWidgetSource_Music, .title = "Radio Song", .body = "The Sample Band",        \
    .icon = TIMELINE_RESOURCE_AUDIO_CASSETTE, .badge_color = {.argb = GColorChromeYellowARGB8} \
  }

PBL_TEST(timeline_peek, card_content) {
  CardConfig cards[] = {
    MESSAGE_TWO_LINES,
    MESSAGE_TWO_LINES,
    {.source = PeekWidgetSource_Notification,
     .title = "Sam",
     .body = "On my way",
     .icon = TIMELINE_RESOURCE_GENERIC_SMS,
     .badge_color = {.argb = GColorIslamicGreenARGB8}},
    MUSIC,
    {.source = PeekWidgetSource_Music,
     .title = "The Longest Song Title Anyone Ever Wrote",
     .body = "Oliver and the Very Long Band Name Orchestra",
     .icon = TIMELINE_RESOURCE_AUDIO_CASSETTE,
     .badge_color = {.argb = GColorChromeYellowARGB8}},
    {.source = PeekWidgetSource_Timeline,
     .title = "Dentist",
     .body = "12 Sample Street",
     .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR},
    {.source = PeekWidgetSource_Timeline,
     .title = "Quarterly planning with Sam and Oliver",
     .body = "Room 4",
     .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR},
    {.source = PeekWidgetSource_Timeline,
     .title = "Quarterly planning with Sam and Oliver",
     .body = "Room 4",
     .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR,
     .settled = true},
    {.source = PeekWidgetSource_Timeline,
     .title = "Quarterly planning with Sam and Oliver",
     .icon = TIMELINE_RESOURCE_TIMELINE_CALENDAR},
  };
  cards[1].settled = true;
  static const int16_t s_expected_y[PBL_ARRAY_SIZE(cards)] = {170, 204, 184, 184, 184,
                                                              184, 170, 184, 184};
  s_music_pos_ms = 80 * PBL_MSEC_PER_SEC;
  s_music_length_ms = 200 * PBL_MSEC_PER_SEC;
  GBitmap *sheet = prv_create_sheet(3, 3);
  for (size_t i = 0; i < PBL_ARRAY_SIZE(cards); i++) {
    prv_set_card(&cards[i]);
    pbl_test_check(prv_get_card_y() == s_expected_y[i]);
    prv_draw_card(sheet, i % 3, i / 3, &s_dark_face, 0);
  }
  pbl_test_check(gbitmap_pbi_eq(sheet, TEST_PBI_FILE));
  gbitmap_destroy(sheet);
}

PBL_TEST(timeline_peek, card_colors) {
  static const FaceConfig s_faces[] = {
    {{.argb = GColorBlackARGB8}, {.argb = GColorPictonBlueARGB8}},
    {{.argb = GColorWhiteARGB8}, {.argb = GColorDarkCandyAppleRedARGB8}},
    {{.argb = GColorBlackARGB8}, {.argb = GColorBlackARGB8}},
    {{.argb = GColorOxfordBlueARGB8}, {.argb = GColorYellowARGB8}},
  };
  s_music_pos_ms = 1;
  s_music_length_ms = 1;
  GBitmap *cover =
      gbitmap_create_blank(GSize(MUSIC_COVER_SIZE, MUSIC_COVER_SIZE), GBitmapFormat8Bit);
  for (int i = 0; i < (MUSIC_COVER_SIZE * MUSIC_COVER_SIZE); i++) {
    const int x = i % MUSIC_COVER_SIZE;
    const int y = i / MUSIC_COVER_SIZE;
    ((uint8_t *)cover->addr)[i] = ((x / 7) + (y / 7)) % 2 ? GColorMagentaARGB8 : GColorCyanARGB8;
  }
  s_cover = cover;
  prv_set_card(&(CardConfig)MUSIC);
  GBitmap *sheet = prv_create_sheet(QuickViewColorCount, PBL_ARRAY_SIZE(s_faces));
  for (s_card_color = 0; s_card_color < QuickViewColorCount; s_card_color++) {
    for (size_t i = 0; i < PBL_ARRAY_SIZE(s_faces); i++) {
      prv_draw_card(sheet, s_card_color, i, &s_faces[i], 0);
    }
  }
  pbl_test_check(gbitmap_pbi_eq(sheet, TEST_PBI_FILE));
  gbitmap_destroy(sheet);
  gbitmap_destroy(cover);
}

PBL_TEST(timeline_peek, card_motion) {
  static const int16_t s_steps[] = {250, 235, 215, 195, 170, 175, 190, 204};
  GBitmap *sheet = prv_create_sheet(4, 2);
  prv_set_card(&(CardConfig)MESSAGE_TWO_LINES);
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_steps); i++) {
    if (i == 5) {
      s_settle_callback(nullptr);
    }
    prv_draw_card(sheet, i % 4, i / 4, &s_dark_face, s_steps[i]);
  }
  pbl_test_check(gbitmap_pbi_eq(sheet, TEST_PBI_FILE));
  gbitmap_destroy(sheet);
}

PBL_TEST(timeline_peek, card_settles_once_per_item) {
  CardConfig card = MESSAGE_TWO_LINES;
  prv_set_card(&card);
  pbl_test_assert(s_settle_callback);
  pbl_test_assert(timeline_peek_get_peek()->card_open);

  // Shown for no longer than it stays open, it leaves without settling
  s_settle_callback = nullptr;
  s_notif_seconds = 5;
  timeline_peek_get_peek()->settle_timer = EVENTED_TIMER_INVALID_ID;
  prv_set_card(&card);
  pbl_test_assert(!s_settle_callback);
  pbl_test_assert_eq(prv_get_card_y(), 170);

  // The same item with other text stays as it is
  s_notif_seconds = QUICK_VIEW_NOTIF_SECONDS_DEFAULT;
  card.settled = true;
  prv_set_card(&card);
  pbl_test_assert_eq(prv_get_card_y(), 204);
  TimelineItem *item = timeline_item_copy(timeline_peek_get_peek()->peek_layout->item);
  timeline_peek_set_widget_item(PeekWidgetSource_Notification, item, nullptr, false);
  timeline_item_destroy(item);
  pbl_test_assert_eq(prv_get_card_y(), 204);
}

PBL_TEST(timeline_peek, card_comes_in_with_the_colors_of_the_face) {
  prv_set_timeline_item(nullptr, false /* animated */);
  timeline_peek_handle_process_start();
  s_face_bitmap = prv_create_face(&s_dark_face);
  timeline_peek_handle_app_frame();

  // The face draws nothing between then and the card
  prv_set_card(&(CardConfig)MESSAGE_TWO_LINES);
  layer_render_tree(&timeline_peek_get_peek()->window.layer, &s_ctx.gcontext);
  const GPoint inside = GPoint(30, 180);
  const GBitmapDataRowInfo row = gbitmap_get_data_row_info(s_face_bitmap, inside.y);
  pbl_test_assert_eq(row.data[inside.x], s_dark_face.accent.argb);
  gbitmap_destroy(s_face_bitmap);
  s_face_bitmap = nullptr;
}

static PeekCardFace prv_pick_colors(PeekCardFace colors, GColor background, GColor accent,
                                    int accent_height) {
  GBitmap *face = prv_create_face(&(FaceConfig){background, background});
  graphics_context_set_fill_color(&s_ctx.gcontext, accent);
  graphics_fill_rect(&s_ctx.gcontext, &GRect(0, 130, PBL_DISPLAY_WIDTH, accent_height));
  peek_card_face_update(&colors, face);
  gbitmap_destroy(face);
  return colors;
}

PBL_TEST(timeline_peek, card_face_colors) {
  PeekCardFace face = prv_pick_colors((PeekCardFace){}, GColorBlack, GColorOrange, 20);
  pbl_test_assert_eq(face.background.argb, GColorBlackARGB8);
  pbl_test_assert_eq(face.accent.argb, GColorOrangeARGB8);

  // A color stays while there is still about as much of it as when it was picked
  face = prv_pick_colors(face, GColorBlack, GColorOrange, 6);
  pbl_test_assert_eq(face.accent.argb, GColorOrangeARGB8);
  face = prv_pick_colors(face, GColorBlack, GColorGreen, 20);
  pbl_test_assert_eq(face.accent.argb, GColorGreenARGB8);
  face = prv_pick_colors(face, GColorWhite, GColorGreen, 20);
  pbl_test_assert_eq(face.background.argb, GColorWhiteARGB8);

  // A few stray pixels, grays and near misses of the background are no accent
  face = prv_pick_colors((PeekCardFace){}, GColorBlack, GColorOrange, 1);
  pbl_test_assert(gcolor_is_invisible(face.accent));
  face = prv_pick_colors((PeekCardFace){}, GColorBlack, GColorLightGray, 40);
  pbl_test_assert(gcolor_is_invisible(face.accent));
  face = prv_pick_colors((PeekCardFace){}, GColorBlack, GColorOxfordBlue, 40);
  pbl_test_assert(gcolor_is_invisible(face.accent));
}
#endif // TIMELINE_PEEK_CARD_SUPPORTED
