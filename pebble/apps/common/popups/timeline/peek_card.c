/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "peek_card.h"

#include <pbl/util/math.h>
#include <pbl/util/string.h>
#include <pbl/util/trig.h>

#include <font_resource_keys.auto.h>
#include <pebble/apps/system/timeline/common.h>
#include <pebble/graphics/app.h>
#include <pebble/graphics/draw/circle.h>
#include <pebble/graphics/draw/graphics.h>
#include <pebble/graphics/fonts/fonts.h>
#include <pebble/graphics/text/perimeter.h>
#include <pebble/graphics/text/text.h>
#include <pebble/services/timeline/attribute.h>
#include <pebble/ui/kino/reel.h>

#if TIMELINE_PEEK_CARD_SUPPORTED

#ifdef CONFIG_SERVICE_MUSIC
#include <pebble/services/music.h>
#endif

//! Where the top edge of a card is, by how much it has to hold.
#define CARD_THREE_LINES_Y TIMELINE_PEEK_CARD_MIN_Y
#define CARD_TWO_LINES_Y   TIMELINE_PEEK_ORIGIN_Y_VISIBLE
#define CARD_ONE_LINE_Y    (204)

#define DISPLAY_RADIUS (PBL_DISPLAY_WIDTH / 2)

#define BADGE_RADIUS_MAX (21)
#define BADGE_RADIUS_MIN (18)
#define BADGE_RING_WIDTH (3)

#define TITLE_FONT_KEY    FONT_KEY_GOTHIC_24_BOLD
#define TITLE_LINE_HEIGHT (24)
#define TITLE_LINE_DELTA  (-3)
#define TITLE_INSET       (8)
#define BODY_FONT_KEY     FONT_KEY_GOTHIC_18
#define BODY_LINE_HEIGHT  (18)
#define BODY_INSET        (10)
#define MAX_LINES         (2)
//! The badge overlaps the box of the title, whose glyphs start lower.
#define TITLE_BADGE_OVERLAP (5)

#define EDGE_WIDTH     (2)
#define PROGRESS_WIDTH (4)
#define PROGRESS_BLEED (2)
//! Keeps the text off the progress arc.
#define PROGRESS_INSET (6)

//! Long enough for any "in 10 minutes".
#define TIME_BUFFER_SIZE (64)

typedef struct CardText {
  const char *text;
  const char *font_key;
  int16_t line_height;
  int16_t line_delta;
  uint8_t inset;
} CardText;

static int16_t prv_badge_radius(int16_t y) {
  const int16_t range = CARD_ONE_LINE_Y - CARD_THREE_LINES_Y;
  const int16_t sunk = PBL_CLAMP(y - CARD_THREE_LINES_Y, 0, range);
  return BADGE_RADIUS_MAX - ((sunk * (BADGE_RADIUS_MAX - BADGE_RADIUS_MIN)) + (range / 2)) / range;
}

static int16_t prv_title_y(int16_t y) {
  return y + prv_badge_radius(y) - TITLE_BADGE_OVERLAP;
}

static int16_t prv_title_height(uint8_t lines) {
  return (lines * TITLE_LINE_HEIGHT) + ((lines - 1) * TITLE_LINE_DELTA) + 1;
}

//! Half of how wide the glass is at y.
static int16_t prv_glass_half_width(int16_t y) {
  const int16_t down = PBL_MIN(PBL_ABS(y - DISPLAY_RADIUS), DISPLAY_RADIUS);
  return integer_sqrt((DISPLAY_RADIUS * DISPLAY_RADIUS) - (down * down));
}

//! Lets a line be as wide as the glass, less the inset on either side. The perimeter of the display
//! shrinks the circle by the inset instead, which near the bottom leaves no room for text.
static GRangeHorizontal prv_get_line_range([[maybe_unused]] const GPerimeter *perimeter,
                                           [[maybe_unused]] const GSize *ctx_size,
                                           GRangeVertical range, uint16_t inset) {
  const int16_t narrowest = PBL_MIN(prv_glass_half_width(range.origin_y),
                                    prv_glass_half_width(range.origin_y + range.size_h));
  const int16_t half_width = PBL_MAX(narrowest - inset, 0);
  return (GRangeHorizontal){.origin_x = DISPLAY_RADIUS - half_width, .size_w = 2 * half_width};
}

//! Each line is as wide as the glass is at rest_y, where the text comes to rest. The words stay on
//! their lines while the card moves.
static void prv_init_text_layout(TextLayoutExtended *text_layout, const CardText *text,
                                 int16_t rest_y) {
  *text_layout = (TextLayoutExtended){};
  GTextLayoutCacheRef layout = (GTextLayoutCacheRef)text_layout;
  graphics_text_layout_set_line_spacing_delta(layout, text->line_delta);
  static const GPerimeter s_perimeter = {.callback = prv_get_line_range};
  graphics_text_attributes_enable_screen_text_flow(layout, text->inset);
  text_layout->flow_data.perimeter.impl = &s_perimeter;
  // One page, taller than the display so no line is moved off it
  graphics_text_attributes_enable_paging(layout, GPoint(0, rest_y),
                                         GRect(0, 0, PBL_DISPLAY_WIDTH, 2 * PBL_DISPLAY_HEIGHT));
}

static GRect prv_text_box(const CardText *text, int16_t y, uint8_t lines) {
  return GRect(0, y, PBL_DISPLAY_WIDTH,
               (lines * text->line_height) + ((lines - 1) * text->line_delta));
}

static uint8_t prv_count_lines(const CardText *text, int16_t y) {
  TextLayoutExtended text_layout;
  prv_init_text_layout(&text_layout, text, y);
  const GSize size = graphics_text_layout_get_max_used_size(
      graphics_context_get_current_context(), text->text, fonts_get_system_font(text->font_key),
      prv_text_box(text, y, MAX_LINES), GTextOverflowModeFill, GTextAlignmentCenter,
      (GTextLayoutCacheRef)&text_layout);
  return (size.h > (text->line_height * 3 / 2)) ? 2 : 1;
}

static void prv_draw_text(GContext *ctx, const CardText *text, int16_t y, int16_t rest_y,
                          uint8_t lines) {
  TextLayoutExtended text_layout;
  prv_init_text_layout(&text_layout, text, rest_y);
  graphics_draw_text(ctx, text->text, fonts_get_system_font(text->font_key),
                     prv_text_box(text, y, lines), GTextOverflowModeFill, GTextAlignmentCenter,
                     (GTextLayoutCacheRef)&text_layout);
}

static bool prv_get_progress(const PeekLayout *layout, uint32_t *pos_ms, uint32_t *length_ms) {
#ifdef CONFIG_SERVICE_MUSIC
  if (layout && (layout->source == PeekWidgetSource_Music) &&
      music_is_progress_reporting_supported()) {
    music_get_pos(pos_ms, length_ms);
    *pos_ms = PBL_MIN(*pos_ms, *length_ms);
    return (*length_ms != 0);
  }
#endif
  return false;
}

static void prv_get_texts(const PeekLayout *layout, char time_buffer[TIME_BUFFER_SIZE],
                          CardText *title, CardText *body) {
  // Music keeps clear of the arc even before the length of the track is known, so the text
  // doesn't move when it is
  const uint8_t inset = (layout->source == PeekWidgetSource_Music) ? PROGRESS_INSET : 0;
  *title = (CardText){
    .text = timeline_layout_get_primary_text(layout->timeline_layout),
    .font_key = TITLE_FONT_KEY,
    .line_height = TITLE_LINE_HEIGHT,
    .line_delta = TITLE_LINE_DELTA,
    .inset = TITLE_INSET + inset,
  };
  *body = (CardText){
    .text = timeline_layout_get_peek_secondary_text(layout->timeline_layout, time_buffer,
                                                    TIME_BUFFER_SIZE),
    .font_key = BODY_FONT_KEY,
    .line_height = BODY_LINE_HEIGHT,
    .inset = BODY_INSET + inset,
  };
}

void peek_card_init(PeekCard *card, const PeekLayout *layout) {
  char time_buffer[TIME_BUFFER_SIZE];
  CardText title;
  CardText body;
  prv_get_texts(layout, time_buffer, &title, &body);
  const bool has_body = !PBL_IS_EMPTY_STRING(body.text);
  const int16_t title_y = prv_title_y(CARD_TWO_LINES_Y);
  const uint8_t title_lines = prv_count_lines(&title, title_y);

  *card = (PeekCard){
    .open_y = CARD_TWO_LINES_Y,
    .rest_y = CARD_TWO_LINES_Y,
    .open_title_lines = 1,
    .rest_title_lines = 1,
    .badge_color = (GColor)attribute_get_uint8(&layout->item->attr_list, AttributeIdBgColor,
                                               TIMELINE_FUTURE_COLOR.argb),
  };
  if (layout->source == PeekWidgetSource_Notification) {
    // Opens to be read, then only says who it is from
    card->rest_y = CARD_ONE_LINE_Y;
    if (has_body) {
      const uint8_t body_lines = prv_count_lines(&body, title_y + prv_title_height(1));
      card->open_y = (body_lines > 1) ? CARD_THREE_LINES_Y : CARD_TWO_LINES_Y;
    } else {
      card->open_title_lines = title_lines;
      card->open_y = (title_lines > 1) ? CARD_TWO_LINES_Y : CARD_ONE_LINE_Y;
    }
  } else if ((title_lines > 1) && (layout->source != PeekWidgetSource_Music)) {
    card->open_title_lines = title_lines;
    if (has_body) {
      // Opens to show all of the title
      card->open_y = CARD_THREE_LINES_Y;
    } else {
      card->rest_title_lines = title_lines;
    }
  }
}

//! The angle from the bottom of the display to where the edge of the card meets the rim.
static int32_t prv_corner_angle(int16_t y) {
  return atan2_lookup(prv_glass_half_width(y), y - DISPLAY_RADIUS);
}

//! The filled part of the arc, as an angle from the left corner of the card.
static int32_t prv_progress_angle(const PeekLayout *layout, int16_t y) {
  uint32_t pos_ms = 0;
  uint32_t length_ms = 0;
  if (!prv_get_progress(layout, &pos_ms, &length_ms)) {
    return 0;
  }
  return (int32_t)(((int64_t)(2 * prv_corner_angle(y)) * pos_ms) / length_ms);
}

int16_t peek_card_get_progress_length(const PeekLayout *layout) {
  if (!layout) {
    return 0;
  }
  // 2 * pi is about 710 / 113
  return ((int64_t)prv_progress_angle(layout, layout->card.rest_y) * DISPLAY_RADIUS * 710) /
         (113 * TRIG_MAX_ANGLE);
}

static void prv_draw_progress(GContext *ctx, const PeekLayout *layout, int16_t y, GColor color) {
  const int32_t angle = prv_progress_angle(layout, y);
  if (angle <= 0) {
    return;
  }
  // The arc starts a little above the edge and is cut level with it
  const GRect clip_box = ctx->draw_state.clip_box;
  grect_clip(&ctx->draw_state.clip_box, &GRect(0, y, PBL_DISPLAY_WIDTH, PBL_DISPLAY_HEIGHT - y));
  const int32_t start = (TRIG_MAX_ANGLE / 2) + prv_corner_angle(y);
  graphics_context_set_fill_color(ctx, color);
  // Reaches past the rim, so that nothing shows outside of it
  const GRect frame = grect_inset(DISP_FRAME, GEdgeInsets(-PROGRESS_BLEED));
  graphics_fill_radial(ctx, frame, GOvalScaleModeFitCircle, PROGRESS_WIDTH + PROGRESS_BLEED,
                       start - angle, start + PBL_DEG_TO_TRIGANGLE(3));
  ctx->draw_state.clip_box = clip_box;
}

//! Draws the cover of the current track as the badge.
//! @return Whether there is one
static bool prv_draw_cover(GContext *ctx, GPoint center, int16_t radius, GColor ring) {
#ifdef CONFIG_SERVICE_MUSIC
  const GBitmap *cover = music_cover_lock();
  if (cover) {
    // Row by row, each as wide as the circle is there
    const GRect bounds = cover->bounds;
    GBitmap rows = *cover;
    graphics_context_set_compositing_mode(ctx, GCompOpAssign);
    for (int16_t dy = -radius; dy <= radius; dy++) {
      const int16_t half = integer_sqrt((radius * radius) - (dy * dy));
      const GRect row =
          GRect((bounds.size.w / 2) - half, (bounds.size.h / 2) + dy, (2 * half) + 1, 1);
      rows.bounds = row;
      grect_clip(&rows.bounds, &bounds);
      const GRect to = {
        .origin = GPoint(center.x - half + (rows.bounds.origin.x - row.origin.x), center.y + dy),
        .size = rows.bounds.size,
      };
      graphics_draw_bitmap_in_rect(ctx, &rows, &to);
    }
    // Smooths the steps the rows leave
    graphics_context_set_stroke_color(ctx, ring);
    graphics_context_set_stroke_width(ctx, BADGE_RING_WIDTH);
    graphics_draw_circle(ctx, center, radius + (BADGE_RING_WIDTH / 2) + 1);
  }
  music_cover_unlock();
  return (cover != nullptr);
#else
  return false;
#endif
}

static void prv_draw_badge(GContext *ctx, const PeekLayout *layout, int16_t y,
                           const PeekCardColors *colors) {
  const int16_t radius = prv_badge_radius(y);
  // The badge comes in and leaves with the card instead of sticking out above the rim
  const int16_t outer_radius = radius + BADGE_RING_WIDTH;
  const int16_t hidden = PBL_MAX(outer_radius - (PBL_DISPLAY_HEIGHT - y), 0);
  const GPoint center = GPoint(PBL_DISPLAY_WIDTH / 2, y + hidden);
  graphics_context_set_fill_color(ctx, colors->ring);
  graphics_fill_circle(ctx, center, outer_radius);
  if ((layout->source == PeekWidgetSource_Music) &&
      prv_draw_cover(ctx, center, radius, colors->ring)) {
    return;
  }
  graphics_context_set_fill_color(ctx, layout->card.badge_color);
  graphics_fill_circle(ctx, center, radius);
  KinoReel *icon = kino_layer_get_reel(&layout->timeline_layout->icon_layer);
  if (icon) {
    const GSize size = kino_reel_get_size(icon);
    kino_reel_draw(icon, ctx, GPoint(center.x - (size.w / 2), center.y - (size.h / 2)));
  }
}

static void prv_draw_content(GContext *ctx, const PeekLayout *layout, int16_t y, bool open,
                             const PeekCardColors *colors) {
  const PeekCard *card = &layout->card;
  char time_buffer[TIME_BUFFER_SIZE];
  CardText title;
  CardText body;
  prv_get_texts(layout, time_buffer, &title, &body);
  const uint8_t title_lines = open ? card->open_title_lines : card->rest_title_lines;
  const int16_t rest_y = open ? card->open_y : card->rest_y;
  graphics_context_set_text_color(ctx, colors->text);
  prv_draw_text(ctx, &title, prv_title_y(y), prv_title_y(rest_y), title_lines);
  if ((rest_y < CARD_ONE_LINE_Y) && !PBL_IS_EMPTY_STRING(body.text)) {
    const int16_t offset = prv_title_height(title_lines);
    const bool two_lines = (rest_y < CARD_TWO_LINES_Y) && (title_lines == 1);
    prv_draw_text(ctx, &body, prv_title_y(y) + offset, prv_title_y(rest_y) + offset,
                  two_lines ? 2 : 1);
  }
}

void peek_card_draw(GContext *ctx, const PeekLayout *layout, int16_t y, bool open,
                    const PeekCardColors *colors) {
  if (y >= PBL_DISPLAY_HEIGHT) {
    return;
  }
  graphics_context_set_antialiased(ctx, true);
  graphics_context_set_fill_color(ctx, colors->fill);
  graphics_fill_rect(ctx, &GRect(0, y, PBL_DISPLAY_WIDTH, PBL_DISPLAY_HEIGHT - y));
  prv_draw_progress(ctx, layout, y, colors->progress);
  if (!gcolor_is_invisible(colors->edge)) {
    graphics_context_set_fill_color(ctx, colors->edge);
    graphics_fill_rect(ctx, &GRect(0, y, PBL_DISPLAY_WIDTH, EDGE_WIDTH));
  }
  if (layout) {
    prv_draw_content(ctx, layout, y, open, colors);
    prv_draw_badge(ctx, layout, y, colors);
  }
}

#endif // TIMELINE_PEEK_CARD_SUPPORTED
