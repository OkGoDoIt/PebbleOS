/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "peek.h"

#include "peek_card.h"

#include <pbl/cron/cron.h>
#include <pbl/kernel/assert.h>
#include <pbl/kernel/malloc.h>
#include <pbl/kernel/time.h>
#include <pbl/kernel/work.h>
#include <pbl/logging/logging.h>
#include <pbl/util/math.h>
#include <pbl/util/size.h>
#include <pbl/util/units.h>

#include <pebble/applib/unobstructed_area_service.h>
#include <pebble/apps/system/timeline/common.h>
#include <pebble/core/event_loop.h>
#include <pebble/graphics/animation/property_animation.h>
#include <pebble/graphics/text/perimeter.h>
#include <pebble/graphics/ui/action_bar_layer_private.h>
#include <pebble/graphics/ui/window_stack.h>
#include <pebble/popups/system_obstruction.h>
#include <pebble/process_management/app_manager.h>
#include <pebble/services/blob_db/pin_db.h>
#include <pebble/services/compositor/compositor.h>
#include <pebble/services/evented_timer.h>
#include <pebble/services/time.h>
#include <pebble/services/timeline/event.h>
#include <pebble/services/timeline/peek.h>
#include <pebble/shell/prefs.h>
#include <pebble/ui/modals/modal_manager.h>
#include <pebble/ui/system_ui.h>

#if defined(CONFIG_SERVICE_PEEK_WIDGETS) && defined(CONFIG_SERVICE_MUSIC)
#define PEEK_MUSIC_WIDGET_SUPPORTED 1
#include <pebble/services/music.h>
#else
#define PEEK_MUSIC_WIDGET_SUPPORTED 0
#endif

#define TIMELINE_PEEK_FRAME_HIDDEN \
  GRect(0, PBL_DISPLAY_HEIGHT, PBL_DISPLAY_WIDTH, TIMELINE_PEEK_HEIGHT)
#define TIMELINE_PEEK_OUTER_BORDER_WIDTH   PBL_IF_RECT_ELSE(2, 1)
#define TIMELINE_PEEK_MULTI_BORDER_WIDTH   (1)
#define TIMELINE_PEEK_MULTI_CONTENT_HEIGHT PBL_IF_RECT_ELSE(2, 1)
#define TIMELINE_PEEK_MAX_CONCURRENT       (2)

#if TIMELINE_PEEK_CARD_SUPPORTED
//! How long a card stays open, long enough to read it.
#define PEEK_CARD_OPEN_MS (5 * PBL_MSEC_PER_SEC)
//! How far the progress arc has to move to be worth a redraw, in pixels.
#define PEEK_CARD_PROGRESS_STEP (4)
//! How often to look at the colors of the watchface. It is also done without a card, seldom, so
//! that one has its colors as it comes in.
#define PEEK_CARD_FACE_INTERVAL_MS        (PBL_MSEC_PER_SEC)
#define PEEK_CARD_FACE_HIDDEN_INTERVAL_MS (30 * PBL_MSEC_PER_SEC)
//! How long after the watchface starts to look at every frame: the first ones may be empty.
#define PEEK_CARD_FACE_START_MS (2 * PBL_MSEC_PER_SEC)
#endif

static TimelinePeek s_peek;

#if TIMELINE_PEEK_CARD_SUPPORTED
static PeekCardFace s_card_face;
static uint64_t s_card_face_started_ms;
static uint64_t s_card_face_updated_ms;
#endif

#if TIMELINE_PEEK_CARD_SUPPORTED
static QuickViewColor prv_get_card_color(void) {
#ifdef CONFIG_SERVICE_PEEK_WIDGETS
  return quick_view_prefs_get_color();
#else
  return QuickViewColor_Solid;
#endif
}
#endif

//! Where the peek is, or is heading, while it is visible.
static GRect prv_get_visible_frame(void) {
#if TIMELINE_PEEK_CARD_SUPPORTED
  const PeekLayout *layout = s_peek.peek_layout;
  const int16_t y = !layout            ? TIMELINE_PEEK_ORIGIN_Y_VISIBLE
                    : s_peek.card_open ? layout->card.open_y
                                       : layout->card.rest_y;
  return GRect(0, y, PBL_DISPLAY_WIDTH, TIMELINE_PEEK_HEIGHT);
#else
  return TIMELINE_PEEK_FRAME_VISIBLE;
#endif
}

static unsigned int prv_get_concurrent_height(unsigned int num_concurrent) {
  // Height of the border and other concurrent contents
  return (
      TIMELINE_PEEK_OUTER_BORDER_WIDTH +
      (num_concurrent * (TIMELINE_PEEK_MULTI_BORDER_WIDTH + TIMELINE_PEEK_MULTI_CONTENT_HEIGHT)));
}

unsigned int timeline_peek_get_concurrent_height(unsigned int num_concurrent) {
  return prv_get_concurrent_height(PBL_MIN(num_concurrent, TIMELINE_PEEK_MAX_CONCURRENT));
}

static void prv_draw_background(GContext *ctx, const GRect *frame_orig, unsigned int num_concurrent,
                                bool icon_on_right) {
  GRect frame = *frame_orig;
#if PBL_RECT
  // Fill all the way to the bottom of the screen
  frame.size.h = PBL_DISPLAY_HEIGHT - frame.origin.y;
#endif
  const GColor background_color = system_theme_get_bg_color();
  graphics_context_set_fill_color(ctx, background_color);
  graphics_fill_rect(ctx, &frame);

  // Draw the icon background
  if (icon_on_right) {
    frame.origin.x += PBL_DISPLAY_WIDTH - TIMELINE_PEEK_ICON_BOX_WIDTH;
  }
  frame.size.w = TIMELINE_PEEK_ICON_BOX_WIDTH;
  graphics_context_set_fill_color(ctx, TIMELINE_FUTURE_COLOR);
  graphics_fill_rect(ctx, &frame);

  // Draw the top border and concurrent event indicators
  frame = *frame_orig;
  const GColor border_color = system_theme_is_dark_mode() ? GColorDarkGray : GColorBlack;
  for (unsigned int i = 0; i <= num_concurrent; i++) {
    const bool has_content = (i < num_concurrent);
    for (unsigned int type = 0; type < (has_content ? 2 : 1); type++) {
      const bool is_outer = (i == 0);
      const bool is_border = (type == 0);
      const int height = (is_outer && is_border) ? TIMELINE_PEEK_OUTER_BORDER_WIDTH
                         : is_border             ? TIMELINE_PEEK_MULTI_BORDER_WIDTH
                                                 : TIMELINE_PEEK_MULTI_CONTENT_HEIGHT;
      frame.size.h = height;
      graphics_context_set_fill_color(ctx, is_border ? border_color : background_color);
      graphics_fill_rect(ctx, &frame);
      frame.origin.y += height;
    }
  }

#if PBL_ROUND
  // Draw the bottom border
  frame = *frame_orig;
  frame.origin.y += frame.size.h - TIMELINE_PEEK_OUTER_BORDER_WIDTH;
  frame.size.h = TIMELINE_PEEK_OUTER_BORDER_WIDTH;
  graphics_context_set_fill_color(ctx, border_color);
  graphics_fill_rect(ctx, &frame);
#endif
}

void timeline_peek_draw_background(GContext *ctx, const GRect *frame, unsigned int num_concurrent) {
  prv_draw_background(ctx, frame, num_concurrent, action_bar_layer_is_on_right());
}

#if PEEK_MUSIC_WIDGET_SUPPORTED && !TIMELINE_PEEK_CARD_SUPPORTED
//! Draws a slim track-progress bar along the bottom of the music widget's content area.
static void prv_draw_music_progress(GContext *ctx, const GRect *frame, bool icon_on_right) {
  if (!music_is_progress_reporting_supported()) {
    return;
  }
  uint32_t pos_ms = 0;
  uint32_t length_ms = 0;
  music_get_pos(&pos_ms, &length_ms);
  if (length_ms == 0) {
    return;
  }
  const int16_t width =
      PBL_DISPLAY_WIDTH - TIMELINE_PEEK_ICON_BOX_WIDTH - (2 * TIMELINE_PEEK_MARGIN);
  const int16_t x =
      frame->origin.x + TIMELINE_PEEK_MARGIN + (icon_on_right ? 0 : TIMELINE_PEEK_ICON_BOX_WIDTH);
  GRect bar = GRect(x, frame->origin.y + frame->size.h - 5, width, 2);
#if PBL_ROUND
  // No further than the glass goes at this height: the bar's ends have to be seen to read it.
  const GRangeHorizontal glass = g_perimeter_for_display->callback(
      g_perimeter_for_display, &GSize(PBL_DISPLAY_WIDTH, PBL_DISPLAY_HEIGHT),
      (GRangeVertical){.origin_y = bar.origin.y, .size_h = bar.size.h}, TIMELINE_PEEK_MARGIN);
  GRange seen = {.origin = x, .size = width};
  grange_clip(&seen, (const GRange *)&glass);
  bar.origin.x = seen.origin;
  bar.size.w = seen.size;
#endif
#if PBL_COLOR
  graphics_context_set_fill_color(ctx, GColorLightGray);
  graphics_fill_rect(ctx, &bar);
#endif
  bar.size.w = (int16_t)(((uint64_t)bar.size.w * pos_ms) / length_ms);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, &bar);
}
#endif

#if TIMELINE_PEEK_CARD_SUPPORTED
static void prv_timeline_peek_update_proc(Layer *layer, GContext *ctx) {
  const TimelinePeek *peek = (TimelinePeek *)layer;
  const PeekLayout *layout = peek->peek_layout;
  const int16_t y = peek->layout_layer.frame.origin.y;
  bool open = peek->card_open;
  if (layout && !open) {
    // The content goes while the card is still on its way down to where it settles
    const int16_t distance = layout->card.rest_y - layout->card.open_y;
    open = (distance > 0) && (y < (layout->card.open_y + (distance * 3 / 10)));
  }
  const PeekCardColors colors = peek_card_get_colors(&s_card_face, prv_get_card_color());
  peek_card_draw(ctx, layout, y, open, &colors);
}
#else
static void prv_timeline_peek_update_proc(Layer *layer, GContext *ctx) {
  TimelinePeek *peek = (TimelinePeek *)layer;
  const unsigned int num_concurrent =
      peek->peek_layout
          ? PBL_MIN(peek->peek_layout->info.num_concurrent, TIMELINE_PEEK_MAX_CONCURRENT)
          : 0;
  // Match the side the cached layout was built for, not the live preference
  const bool icon_on_right =
      peek->peek_layout ? peek->peek_layout->icon_on_right : action_bar_layer_is_on_right();
  if (peek->removing_concurrent && (num_concurrent > 0)) {
    prv_draw_background(ctx, &TIMELINE_PEEK_FRAME_VISIBLE, num_concurrent - 1, icon_on_right);
  }
  prv_draw_background(ctx, &peek->layout_layer.frame, num_concurrent, icon_on_right);
#if PEEK_MUSIC_WIDGET_SUPPORTED
  if (peek->peek_layout && (peek->peek_layout->source == PeekWidgetSource_Music)) {
    prv_draw_music_progress(ctx, &peek->layout_layer.frame, icon_on_right);
  }
#endif
}
#endif // TIMELINE_PEEK_CARD_SUPPORTED

static void prv_redraw([[maybe_unused]] void *data) {
  TimelinePeek *peek = &s_peek;
  layer_mark_dirty(&peek->layout_layer);
}

static void prv_cron_callback(struct pbl_cron_job *job, [[maybe_unused]] void *data) {
  main_work_call(prv_redraw, nullptr);
  pbl_cron_job_schedule(job);
}

static struct pbl_cron_job s_timeline_peek_job = {
  .minute = PBL_CRON_MINUTE_ANY,
  .hour = PBL_CRON_HOUR_ANY,
  .mday = PBL_CRON_MDAY_ANY,
  .month = PBL_CRON_MONTH_ANY,
  .cb = prv_cron_callback,
};

#if PEEK_MUSIC_WIDGET_SUPPORTED
static void prv_redraw_progress([[maybe_unused]] void *data) {
#if TIMELINE_PEEK_CARD_SUPPORTED
  // A 3 minute track moves the arc by less than two pixels a second
  static int16_t s_length;
  const int16_t length = peek_card_get_progress_length(s_peek.peek_layout);
  if (PBL_ABS(length - s_length) < PEEK_CARD_PROGRESS_STEP) {
    return;
  }
  s_length = length;
#endif
  prv_redraw(nullptr);
}

static void prv_music_refresh_timer_cb(struct pbl_work *work) {
  main_work_call(prv_redraw_progress, nullptr);
}

static struct pbl_wallclock_work s_music_refresh_timer;
static bool s_music_refresh_timer_active;

//! Keeps a 1 Hz redraw running while the music widget is on screen so its progress bar
//! tracks the extrapolated track position.
static void prv_update_music_refresh_timer(void) {
  TimelinePeek *peek = &s_peek;
  const bool active = (peek->visible && (peek->source == PeekWidgetSource_Music));
  if (active == s_music_refresh_timer_active) {
    return;
  }
  s_music_refresh_timer_active = active;
  if (active) {
    pbl_wallclock_work_init(&s_music_refresh_timer, prv_music_refresh_timer_cb);
    pbl_wallclock_work_start(&pbl_sys_workq, &s_music_refresh_timer, 1, 1);
  } else {
    pbl_wallclock_work_stop(&s_music_refresh_timer);
  }
}
#else
static void prv_update_music_refresh_timer(void) {
}
#endif

static void prv_destroy_layout(void) {
  TimelinePeek *peek = &s_peek;
  if (!peek->peek_layout) {
    return;
  }

  layout_destroy(&peek->peek_layout->timeline_layout->layout_layer);
  timeline_item_destroy(peek->peek_layout->item);
  pbl_free(peek->peek_layout);
  peek->peek_layout = nullptr;
}

static PeekLayout *prv_create_layout(TimelineItem *item, unsigned int num_concurrent,
                                     PeekWidgetSource source,
                                     const AppResourceInfo *icon_override) {
  PeekLayout *layout = pbl_zalloc_check(sizeof(PeekLayout));
  item = timeline_item_copy(item);
  layout->item = item;
  layout->source = source;
  timeline_layout_init_info(&layout->info, item, time_util_get_midnight_of(pbl_realtime()));
  layout->info.num_concurrent = num_concurrent;
  if (icon_override) {
    layout->info.icon_res_info_override = *icon_override;
  }
  layout->icon_on_right = action_bar_layer_is_on_right();
  const LayoutLayerConfig config = {
    .frame = &GRect(0, 0, PBL_DISPLAY_WIDTH, TIMELINE_PEEK_HEIGHT),
    .attributes = &item->attr_list,
    .mode = LayoutLayerModePeek,
    .app_id = &item->header.parent_id,
    .context = &layout->info,
  };
  layout->timeline_layout = (TimelineLayout *)layout_create(item->header.layout, &config);
#if TIMELINE_PEEK_CARD_SUPPORTED
  peek_card_init(&layout->card, layout);
#endif
  return layout;
}

static void prv_set_layout(PeekLayout *layout) {
  prv_destroy_layout();
  TimelinePeek *peek = &s_peek;
  peek->peek_layout = layout;
#if !TIMELINE_PEEK_CARD_SUPPORTED
  // The card draws the content itself
  layer_add_child(&peek->layout_layer, &peek->peek_layout->timeline_layout->layout_layer.layer);
#endif
}

static void prv_unschedule_animation(TimelinePeek *peek) {
  animation_unschedule(peek->animation);
  peek->animation = nullptr;
}

//! Returns true if we're running an upscaled legacy app in scaling mode.
static bool prv_is_upscaled_app(void) {
  GSize app_framebuffer_size;
  app_manager_get_framebuffer_size(&app_framebuffer_size);
  if (app_framebuffer_size.h == PBL_DISPLAY_HEIGHT) {
    return false; // Native app, not upscaled
  }
#if defined(CONFIG_APP_SCALING) && defined(CONFIG_SHELL_PREFS)
  // On platforms that support scaling mode, check the preference
  return shell_prefs_get_legacy_app_render_mode() >= LegacyAppRenderMode_ScalingNearest;
#else
  return false; // Other platforms use bezel mode only
#endif
}

static bool prv_should_use_unobstructed_area(void) {
  GSize app_framebuffer_size;
  app_manager_get_framebuffer_size(&app_framebuffer_size);
  // For upscaled apps in scaling mode, the peek always covers part of the scaled content,
  // so we need to notify the app.
  // For bezel mode or native apps, check if the gap is less than peek height.
  if (prv_is_upscaled_app()) {
    return true;
  }
  return (PBL_DISPLAY_HEIGHT - app_framebuffer_size.h) < TIMELINE_PEEK_HEIGHT;
}

//! Scales a display Y coordinate to framebuffer coordinates for upscaled apps.
//! For native apps or bezel mode, returns the coordinate unchanged.
static int16_t prv_scale_y_to_framebuffer(int16_t display_y) {
  if (!prv_is_upscaled_app()) {
    return display_y;
  }
  GSize app_framebuffer_size;
  app_manager_get_framebuffer_size(&app_framebuffer_size);
  // From display coordinates to framebuffer coordinates, through where the app is shown
  const GRect frame = compositor_get_scaled_app_frame(app_framebuffer_size);
  const int16_t y = ((display_y - frame.origin.y) * app_framebuffer_size.h) / frame.size.h;
  return PBL_CLAMP(y, 0, app_framebuffer_size.h);
}

static int16_t prv_compose_obstruction_y(int16_t peek_y) {
  return system_obstruction_compose(SystemOverlayTimelinePeek, peek_y);
}

static void prv_peek_frame_setup(Animation *animation) {
  PropertyAnimation *prop_anim = (PropertyAnimation *)animation;
  TimelinePeek *peek;
  property_animation_subject(prop_anim, (void *)&peek, false /* set */);
  GRect from_frame;
  property_animation_get_from_grect(prop_anim, &from_frame);
  GRect to_frame;
  property_animation_get_to_grect(prop_anim, &to_frame);
  if (prv_should_use_unobstructed_area()) {
    unobstructed_area_service_will_change(
        prv_compose_obstruction_y(prv_scale_y_to_framebuffer(from_frame.origin.y)),
        prv_compose_obstruction_y(prv_scale_y_to_framebuffer(to_frame.origin.y)));
  }
}

static void prv_peek_frame_update(Animation *animation, AnimationProgress progress) {
  PropertyAnimation *prop_anim = (PropertyAnimation *)animation;
  property_animation_update_grect(prop_anim, progress);
  TimelinePeek *peek;
  property_animation_subject(prop_anim, (void *)&peek, false /* set */);
  GRect to_frame;
  property_animation_get_to_grect(prop_anim, &to_frame);
  if (prv_should_use_unobstructed_area()) {
    unobstructed_area_service_change(
        prv_compose_obstruction_y(prv_scale_y_to_framebuffer(peek->layout_layer.frame.origin.y)),
        prv_compose_obstruction_y(prv_scale_y_to_framebuffer(to_frame.origin.y)), progress);
  }
}

static void prv_peek_frame_teardown(Animation *animation) {
  PropertyAnimation *prop_anim = (PropertyAnimation *)animation;
  GRect to_frame;
  property_animation_get_to_grect(prop_anim, &to_frame);
  if (prv_should_use_unobstructed_area()) {
    unobstructed_area_service_did_change(
        prv_compose_obstruction_y(prv_scale_y_to_framebuffer(to_frame.origin.y)));
  }
}

static GRect prv_peek_frame_getter(void *subject) {
  TimelinePeek *peek = subject;
  GRect frame;
  layer_get_frame(&peek->layout_layer, &frame);
  return frame;
}

static void prv_peek_frame_setter(void *subject, GRect frame) {
  TimelinePeek *peek = subject;
  layer_set_frame(&peek->layout_layer, &frame);
}

static const PropertyAnimationImplementation s_peek_prop_impl = {
  .base =
      {
        .setup = prv_peek_frame_setup,
        .update = prv_peek_frame_update,
        .teardown = prv_peek_frame_teardown,
      },
  .accessors = {
    .getter.grect = prv_peek_frame_getter,
    .setter.grect = prv_peek_frame_setter,
  },
};

static void prv_peek_anim_stopped(Animation *animation, bool finished, void *context) {
  TimelinePeek *peek = &s_peek;
  if (context) {
    // Replace the previous item with the next item
    PeekLayout *layout = context;
    prv_set_layout(layout);
    // Reset the frame
    const GRect frame = prv_get_visible_frame();
    layer_set_frame(&peek->layout_layer, &frame);
  } else if (!peek->visible) {
    // If the peek was becoming hidden, destroy the timeline layout
    prv_destroy_layout();
  }
  peek->removing_concurrent = false;
}

static const AnimationHandlers s_peek_anim_handlers = {
  .stopped = prv_peek_anim_stopped,
};

static void prv_transition_frame(TimelinePeek *peek, bool visible, bool animated) {
  prv_unschedule_animation(peek);

  const bool last_visible = peek->visible;
  peek->visible = visible;
  GRect to_frame = visible ? prv_get_visible_frame() : TIMELINE_PEEK_FRAME_HIDDEN;
  if ((last_visible == visible) && grect_equal(&peek->layout_layer.frame, &to_frame)) {
    // No change
    return;
  }

  if (!animated) {
    layer_set_frame(&peek->layout_layer, &to_frame);
    return;
  }

  PropertyAnimation *prop_anim =
      property_animation_create(&s_peek_prop_impl, peek, nullptr, nullptr);
  property_animation_set_from_grect(prop_anim, &peek->layout_layer.frame);
  property_animation_set_to_grect(prop_anim, &to_frame);
  Animation *animation = property_animation_get_animation(prop_anim);
  animation_set_duration(animation, interpolate_moook_duration());
  animation_set_custom_interpolation(animation, interpolate_moook);
  animation_set_handlers(animation, s_peek_anim_handlers, nullptr);

  peek->animation = animation;
  animation_schedule(animation);
}

#define EXTENDED_BOUNCE_BACK (2 * INTERPOLATE_MOOOK_BOUNCE_BACK)

static const int32_t s_extended_moook_out[] = {
  EXTENDED_BOUNCE_BACK, INTERPOLATE_MOOOK_BOUNCE_BACK, 2, 1, 0
};
static const MoookConfig s_extended_moook_out_config = {
  .frames_out = s_extended_moook_out,
  .num_frames_out = PBL_ARRAY_SIZE(s_extended_moook_out),
  .no_bounce_back = true,
};

static int64_t prv_interpolate_extended_moook_out(AnimationProgress progress, int64_t from,
                                                  int64_t to) {
  return interpolate_moook_custom(progress, from, to, &s_extended_moook_out_config);
}

#if !TIMELINE_PEEK_CARD_SUPPORTED
static Animation *prv_create_transition_adding_concurrent(TimelinePeek *peek, PeekLayout *layout) {
  const int height_shrink = 20;
  GRect frame_normal = TIMELINE_PEEK_FRAME_VISIBLE;
  GRect frame_shrink = grect_inset(frame_normal, GEdgeInsets(0, 0, height_shrink, 0));
  // Starting with shrink instead of ending with it will flash white
  PropertyAnimation *white_prop_anim =
      property_animation_create_layer_frame(&peek->layout_layer, &frame_shrink, &frame_normal);
  Animation *white_animation = property_animation_get_animation(white_prop_anim);
  animation_set_duration(white_animation, ANIMATION_TARGET_FRAME_INTERVAL_MS);
  animation_set_handlers(white_animation, s_peek_anim_handlers, layout);

  GRect frame_bounce = grect_inset(frame_normal, GEdgeInsets(-EXTENDED_BOUNCE_BACK, 0, 0, 0));
  PropertyAnimation *bounce_prop_anim =
      property_animation_create_layer_frame(&peek->layout_layer, &frame_bounce, &frame_normal);
  Animation *bounce_animation = property_animation_get_animation(bounce_prop_anim);
  animation_set_duration(bounce_animation,
                         interpolate_moook_custom_duration(&s_extended_moook_out_config));
  animation_set_custom_interpolation(bounce_animation, prv_interpolate_extended_moook_out);
  return animation_sequence_create(white_animation, bounce_animation, nullptr);
}

static const int32_t s_custom_moook_in[] = {0, 1, INTERPOLATE_MOOOK_BOUNCE_BACK};
static const MoookConfig s_custom_moook_in_config = {
  .frames_in = s_custom_moook_in,
  .num_frames_in = PBL_ARRAY_SIZE(s_custom_moook_in),
};

static int64_t prv_interpolate_custom_moook_in(AnimationProgress progress, int64_t from,
                                               int64_t to) {
  return interpolate_moook_custom(progress, from, to, &s_custom_moook_in_config);
}

static int64_t prv_interpolate_moook_out(AnimationProgress progress, int64_t from, int64_t to) {
  return interpolate_moook_out(progress, from, to, 0 /* num_frames_from */,
                               false /* bounce_back */);
}

static Animation *prv_create_transition_removing_concurrent(TimelinePeek *peek,
                                                            PeekLayout *layout) {
  PropertyAnimation *remove_prop_anim = property_animation_create_layer_frame(
      &peek->layout_layer, &TIMELINE_PEEK_FRAME_VISIBLE, &TIMELINE_PEEK_FRAME_HIDDEN);
  Animation *remove_animation = property_animation_get_animation(remove_prop_anim);
  // Cut out the last frame
  animation_set_duration(remove_animation,
                         interpolate_moook_custom_duration(&s_custom_moook_in_config));
  animation_set_custom_interpolation(remove_animation, prv_interpolate_custom_moook_in);
  animation_set_handlers(remove_animation, s_peek_anim_handlers, layout);

  GRect bounds_normal = {.size = TIMELINE_PEEK_FRAME_VISIBLE.size};
  GRect bounds_bounce = {.origin.y = TIMELINE_PEEK_HEIGHT, .size = bounds_normal.size};
  PropertyAnimation *bounce_prop_anim =
      property_animation_create_layer_bounds(&peek->layout_layer, &bounds_bounce, &bounds_normal);
  Animation *bounce_animation = property_animation_get_animation(bounce_prop_anim);
  animation_set_duration(bounce_animation, interpolate_moook_out_duration());
  animation_set_custom_interpolation(bounce_animation, prv_interpolate_moook_out);
  return animation_sequence_create(remove_animation, bounce_animation, nullptr);
}

static void prv_transition_concurrent(TimelinePeek *peek, PeekLayout *layout) {
  const unsigned int old_num_concurrent = peek->peek_layout->info.num_concurrent;
  const unsigned int new_num_concurrent = layout->info.num_concurrent;
  if (uuid_equal(&peek->peek_layout->item->header.id, &layout->item->header.id) &&
      (old_num_concurrent == new_num_concurrent)) {
    // Either nothing changed or the item content changed, just set the layout
    prv_set_layout(layout);
    return;
  }

  prv_unschedule_animation(peek);

  Animation *animation = nullptr;
  if (peek->peek_layout && (old_num_concurrent < new_num_concurrent)) {
    animation = prv_create_transition_adding_concurrent(peek, layout);
  } else {
    animation = prv_create_transition_removing_concurrent(peek, layout);
    peek->removing_concurrent = true;
  }

  peek->animation = animation;
  animation_schedule(animation);
}
#else
//! Draws attention to a card whose content was replaced without the card changing its height.
static void prv_bounce_card(TimelinePeek *peek) {
  const GRect to_frame = prv_get_visible_frame();
  const GRect from_frame = grect_inset(to_frame, GEdgeInsets(-EXTENDED_BOUNCE_BACK, 0, 0, 0));
  PropertyAnimation *prop_anim = property_animation_create_layer_frame(
      &peek->layout_layer, (GRect *)&from_frame, (GRect *)&to_frame);
  Animation *animation = property_animation_get_animation(prop_anim);
  animation_set_duration(animation,
                         interpolate_moook_custom_duration(&s_extended_moook_out_config));
  animation_set_custom_interpolation(animation, prv_interpolate_extended_moook_out);
  animation_set_handlers(animation, s_peek_anim_handlers, nullptr);
  peek->animation = animation;
  animation_schedule(animation);
}
#endif // !TIMELINE_PEEK_CARD_SUPPORTED

static void prv_push_timeline_peek(void *unused) {
  timeline_peek_push();
}

void timeline_peek_init(void) {
  TimelinePeek *peek = &s_peek;
  *peek = (TimelinePeek){
#ifndef CONFIG_SHELL_SDK
    .enabled = timeline_peek_prefs_get_enabled(),
#endif
  };
  window_init(&peek->window, WINDOW_NAME("Timeline Peek"));
  window_set_focusable(&peek->window, false);
  window_set_transparent(&peek->window, true);
  layer_set_update_proc(&peek->window.layer, prv_timeline_peek_update_proc);
  layer_init(&peek->layout_layer, &TIMELINE_PEEK_FRAME_HIDDEN);
  layer_add_child(&peek->window.layer, &peek->layout_layer);

  timeline_peek_set_show_before_time(timeline_peek_prefs_get_before_time() * PBL_SEC_PER_MIN);

  // Wait one event loop to show the timeline peek
  main_work_call(prv_push_timeline_peek, nullptr);
}

static bool prv_can_animate(void) {
  return app_manager_is_watchface_running();
}

#if TIMELINE_PEEK_CARD_SUPPORTED
static void prv_settle_card([[maybe_unused]] void *data) {
  TimelinePeek *peek = &s_peek;
  peek->settle_timer = EVENTED_TIMER_INVALID_ID;
  peek->card_open = false;
  if (peek->visible) {
    prv_transition_frame(peek, true /* visible */, prv_can_animate());
  }
}

//! Whether the card settles before it goes away.
static bool prv_card_settles(const TimelinePeek *peek) {
#ifdef CONFIG_SERVICE_PEEK_WIDGETS
  if (peek->source == PeekWidgetSource_Notification) {
    return (quick_view_prefs_get_notif_seconds() * PBL_MSEC_PER_SEC) > PEEK_CARD_OPEN_MS;
  }
#endif
  return true;
}
#endif

static void prv_set_visible(bool visible, bool animated) {
  TimelinePeek *peek = &s_peek;
  if (!peek->started && visible) {
    pbl_cron_job_schedule(&s_timeline_peek_job);
  } else {
    pbl_cron_job_unschedule(&s_timeline_peek_job);
  }
  prv_transition_frame(peek, visible, animated);
#if TIMELINE_PEEK_CARD_SUPPORTED
  if (visible && peek->card_open && (peek->settle_timer == EVENTED_TIMER_INVALID_ID) &&
      prv_card_settles(peek)) {
    peek->settle_timer =
        evented_timer_register(PEEK_CARD_OPEN_MS, false /* repeating */, prv_settle_card, nullptr);
  }
#endif
  prv_update_music_refresh_timer();
}

void timeline_peek_set_visible(bool visible, bool animated) {
  TimelinePeek *peek = &s_peek;
#ifndef CONFIG_SHELL_SDK
  if (!peek->exists) {
    visible = false;
  }
#endif
  bool enabled = peek->enabled;
#ifdef CONFIG_SERVICE_PEEK_WIDGETS
  // The Timeline Quick View toggle only governs timeline content; the other widget sources
  // carry their own prefs, enforced by the widget arbiter.
  if ((peek->source != PeekWidgetSource_Timeline) && (peek->source != PeekWidgetSource_None)) {
    enabled = true;
  }
#endif
  prv_set_visible((app_manager_is_watchface_running() && enabled && visible),
                  (prv_can_animate() && animated));
}

#if TIMELINE_PEEK_CARD_SUPPORTED
static void prv_set_content(PeekWidgetSource source, TimelineItem *item, bool started,
                            unsigned int num_concurrent, bool first,
                            const AppResourceInfo *icon_override, bool animated) {
  TimelinePeek *peek = &s_peek;
  animated = (prv_can_animate() && animated);
  // A card on its way out takes its content with it, so finish that before setting any
  prv_unschedule_animation(peek);

  const bool was_visible = peek->visible;
  peek->source = item ? source : PeekWidgetSource_None;
  peek->exists = (item != nullptr);
  peek->started = started;
  peek->first = first;

  bool is_new = false;
  if (item) {
    PeekLayout *layout = prv_create_layout(item, num_concurrent, source, icon_override);
    is_new = !peek->peek_layout ||
             !uuid_equal(&peek->peek_layout->item->header.id, &layout->item->header.id);
    prv_set_layout(layout);
    if (is_new) {
      evented_timer_cancel(peek->settle_timer);
      peek->settle_timer = EVENTED_TIMER_INVALID_ID;
      peek->card_open = true;
    }
    peek->card_open = peek->card_open && (layout->card.open_y != layout->card.rest_y);
  }
  timeline_peek_set_visible(peek->exists, animated);
  if (!item && !peek->animation) {
    prv_destroy_layout();
  } else if (is_new && animated && was_visible && peek->visible && !peek->animation) {
    prv_bounce_card(peek);
  }
  layer_mark_dirty(&peek->layout_layer);
}
#else
static void prv_set_content(PeekWidgetSource source, TimelineItem *item, bool started,
                            unsigned int num_concurrent, bool first,
                            const AppResourceInfo *icon_override, bool animated) {
  TimelinePeek *peek = &s_peek;
  animated = (prv_can_animate() && animated);
  if (!animated) {
    // We are not animating and thus don't need to retain the layout
    prv_destroy_layout();
  }

  peek->source = item ? source : PeekWidgetSource_None;
  peek->exists = (item != nullptr);
  peek->started = started;
  peek->first = first;
  timeline_peek_set_visible(peek->exists, animated);

  PeekLayout *layout =
      item ? prv_create_layout(item, num_concurrent, source, icon_override) : nullptr;
  if (animated && !peek->animation && peek->visible) {
    // Swap the layout in an animation
    prv_transition_concurrent(peek, layout);
  } else if (layout) {
    // Immediately set the new layout
    prv_set_layout(layout);
  }
  prv_update_music_refresh_timer();
}
#endif // TIMELINE_PEEK_CARD_SUPPORTED

void timeline_peek_set_item(TimelineItem *item, bool started, unsigned int num_concurrent,
                            bool first, bool animated) {
  prv_set_content(PeekWidgetSource_Timeline, item, started, num_concurrent, first,
                  NULL /* icon_override */, animated);
}

#ifdef CONFIG_SERVICE_PEEK_WIDGETS
void timeline_peek_set_widget_item(PeekWidgetSource source, TimelineItem *item,
                                   const AppResourceInfo *icon_override, bool animated) {
  PBL_ASSERTN(item && (source != PeekWidgetSource_Timeline) && (source != PeekWidgetSource_None));
  prv_set_content(source, item, true /* started */, 0 /* num_concurrent */, false /* first */,
                  icon_override, animated);
}

PeekWidgetSource timeline_peek_get_source(void) {
  TimelinePeek *peek = &s_peek;
  return peek->peek_layout ? peek->peek_layout->source : PeekWidgetSource_None;
}

bool timeline_peek_is_enabled(void) {
  return s_peek.enabled;
}

void timeline_peek_note_future_empty(bool is_future_empty) {
  s_peek.future_empty = is_future_empty;
}
#endif

void timeline_peek_dismiss(void) {
  TimelinePeek *peek = &s_peek;
  if (!peek->peek_layout) {
    return;
  }
#ifdef CONFIG_SERVICE_PEEK_WIDGETS
  if (peek->peek_layout->source != PeekWidgetSource_Timeline) {
    // Widget dismissal is routed through peek_widgets_handle_dismiss()
    return;
  }
#endif
  TimelineItem *item = peek->peek_layout->item;
  const int rv = pin_db_set_status_bits(&item->header.id, TimelineItemStatusDismissed);
  if (rv == 0) {
    timeline_event_refresh();
  } else {
    char uuid_buffer[UUID_STRING_BUFFER_LENGTH];
    uuid_to_string(&item->header.id, uuid_buffer);
    PBL_LOG_WRN("Failed to dismiss Timeline Peek event %s (status: %d)", uuid_buffer, rv);
  }
}

int16_t timeline_peek_get_origin_y(void) {
  TimelinePeek *peek = &s_peek;
  return peek->layout_layer.frame.origin.y;
}

int16_t timeline_peek_get_obstruction_origin_y(void) {
  if (prv_should_use_unobstructed_area()) {
    return prv_scale_y_to_framebuffer(timeline_peek_get_origin_y());
  }
  // Not using unobstructed area - return framebuffer height to indicate no obstruction
  GSize app_framebuffer_size;
  app_manager_get_framebuffer_size(&app_framebuffer_size);
  return app_framebuffer_size.h;
}

void timeline_peek_get_item_id(TimelineItemId *item_id_out) {
  TimelinePeek *peek = &s_peek;
  bool valid = (peek->enabled && peek->visible && peek->exists && peek->peek_layout);
#ifdef CONFIG_SERVICE_PEEK_WIDGETS
  // Only timeline content carries a pin id; widget items are synthetic.
  valid = valid && (peek->peek_layout->source == PeekWidgetSource_Timeline);
#endif
  *item_id_out = valid ? peek->peek_layout->item->header.id : UUID_INVALID;
}

bool timeline_peek_is_first_event(void) {
  TimelinePeek *peek = &s_peek;
  return peek->first;
}

bool timeline_peek_is_future_empty(void) {
  TimelinePeek *peek = &s_peek;
  return peek->future_empty;
}

void timeline_peek_push(void) {
  TimelinePeek *peek = &s_peek;
  modal_window_push(&peek->window, ModalPriorityDiscreet, true);
}

void timeline_peek_set_enabled(bool enabled) {
  TimelinePeek *peek = &s_peek;
  peek->enabled = enabled;
#if defined(CONFIG_SERVICE_PEEK_WIDGETS) && !defined(CONFIG_SHELL_SDK)
  // Let the widget arbiter re-elect: a lower-priority widget may take over the surface when
  // the timeline peek is disabled, and timeline content returns when it is re-enabled.
  peek_widgets_handle_prefs_changed();
#else
  timeline_peek_set_visible(enabled, true /* animated */);
#endif
}

void timeline_peek_handle_peek_changed(void) {
  struct timeline_peek_state state;
  timeline_peek_get_state(&state);
  TimelinePeek *peek = &s_peek;
  peek->future_empty = state.is_future_empty;
  bool show = false;
  bool started = false;
  if (!uuid_is_invalid(&state.item_id)) {
    switch (state.time_type) {
      case TimelinePeekTimeType_None:
      case TimelinePeekTimeType_SomeTimeNext:
      case TimelinePeekTimeType_WillEnd:
        break;
      case TimelinePeekTimeType_ShowWillStart:
        show = true;
        break;
      case TimelinePeekTimeType_ShowStarted:
        show = true;
        started = true;
        break;
    }
  }
  TimelineItem item = {};
  if (show) {
    const int rv = pin_db_get(&state.item_id, &item);
    // We failed to read the pin since it may have been deleted immediately. We will probably
    // momentarily recover from another peek event resulting from the delete.
    show = (rv == 0);
  }
  if (show) {
    timeline_peek_set_item(&item, started, state.num_concurrent, state.is_first_event,
                           true /* animated */);
  } else {
    timeline_peek_set_item(nullptr, false /* started */, 0 /* num_concurrent */,
                           false /* is_first_event */, true /* animated */);
  }
  timeline_item_free_allocated_buffer(&item);
}

#if TIMELINE_PEEK_CARD_SUPPORTED
void timeline_peek_redraw(void) {
  prv_redraw(nullptr);
}

void timeline_peek_handle_app_frame(void) {
  TimelinePeek *peek = &s_peek;
  const QuickViewColor color = prv_get_card_color();
  if (!app_manager_is_watchface_running() ||
      ((color != QuickViewColor_Solid) && (color != QuickViewColor_Line))) {
    return;
  }
  const uint32_t interval_ms =
      peek->visible ? PEEK_CARD_FACE_INTERVAL_MS : PEEK_CARD_FACE_HIDDEN_INTERVAL_MS;
  const uint64_t now_ms = pbl_uptime_ms();
  if (((now_ms - s_card_face_started_ms) >= PEEK_CARD_FACE_START_MS) &&
      ((now_ms - s_card_face_updated_ms) < interval_ms)) {
    return;
  }
  s_card_face_updated_ms = now_ms;
  const GBitmap frame = compositor_get_app_framebuffer_as_bitmap();
  if (peek_card_face_update(&s_card_face, &frame)) {
    layer_mark_dirty(&peek->layout_layer);
  }
}
#endif

void timeline_peek_handle_process_start(void) {
#if TIMELINE_PEEK_CARD_SUPPORTED
  s_card_face = (PeekCardFace){};
  s_card_face_started_ms = pbl_uptime_ms();
#endif
  timeline_peek_set_visible(true, false /* animated */);
#if defined(CONFIG_SERVICE_PEEK_WIDGETS) && !defined(CONFIG_SHELL_SDK)
  if (app_manager_is_watchface_running()) {
    peek_widgets_handle_watchface_started();
  }
#endif
}

void timeline_peek_handle_process_kill(void) {
  timeline_peek_set_visible(false, false /* animated */);
}

#if UNITTEST
TimelinePeek *timeline_peek_get_peek(void) {
  return &s_peek;
}
#endif
