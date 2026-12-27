/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "peek_card.h"

#include <pbl/util/math.h>

#include <pebble/graphics/draw/gtypes.h>

#if TIMELINE_PEEK_CARD_SUPPORTED

//! Every second pixel of every second row picks the same colors as all of them do.
#define SAMPLE_STEP (2)

//! A background covers at least this much of the face. Below it, as on a photo, black or white
//! stands in for it.
#define BACKGROUND_MIN_PERCENT (35)
//! An accent covers at least this much, in tenths of a percent.
#define ACCENT_MIN_PERMILLE (12)
//! The colors in use stay while they still have this much of the share a new one would have.
#define KEEP_PERCENT (50)

#define COLOR_COUNT (64)

//! Brightness from 0 to 255.
static int32_t prv_luminance(GColor color) {
  return ((299 * color.r + 587 * color.g + 114 * color.b) * 85) / 1000;
}

//! How far from gray, from 0 to 3.
static int32_t prv_chroma(GColor color) {
  return PBL_MAX(PBL_MAX(color.r, color.g), color.b) - PBL_MIN(PBL_MIN(color.r, color.g), color.b);
}

//! Whether two colors are the same or one step of one channel apart, too close to tell apart.
static bool prv_is_near(GColor a, GColor b) {
  return (PBL_ABS(a.r - b.r) + PBL_ABS(a.g - b.g) + PBL_ABS(a.b - b.b)) <= 1;
}

static GColor prv_readable_on(GColor color) {
  return (prv_luminance(color) >= 115) ? GColorBlack : GColorWhite;
}

static GColor prv_color_at(int index) {
  return (GColor){.argb = (uint8_t)(0xC0 | index)};
}

typedef struct Histogram {
  uint16_t counts[COLOR_COUNT];
  uint32_t total;
} Histogram;

static void prv_count(Histogram *histogram, const GBitmap *frame) {
  *histogram = (Histogram){};
  const GRect bounds = frame->bounds;
  for (int16_t y = 0; y < bounds.size.h; y += SAMPLE_STEP) {
    const GBitmapDataRowInfo row = gbitmap_get_data_row_info(frame, bounds.origin.y + y);
    const int16_t end = PBL_MIN(row.max_x, bounds.origin.x + bounds.size.w - 1);
    for (int16_t x = PBL_MAX(row.min_x, bounds.origin.x); x <= end; x += SAMPLE_STEP) {
      histogram->counts[row.data[x] & (COLOR_COUNT - 1)]++;
      histogram->total++;
    }
  }
}

static GColor prv_pick_background(const Histogram *histogram, GColor current) {
  int best = 0;
  uint32_t brightness = 0;
  for (int i = 0; i < COLOR_COUNT; i++) {
    if (histogram->counts[i] > histogram->counts[best]) {
      best = i;
    }
    brightness += histogram->counts[i] * prv_luminance(prv_color_at(i));
  }
  if ((histogram->counts[best] * 100) < (histogram->total * BACKGROUND_MIN_PERCENT)) {
    return ((brightness / histogram->total) >= 128) ? GColorWhite : GColorBlack;
  }
  if (!gcolor_is_invisible(current) && ((histogram->counts[current.argb & (COLOR_COUNT - 1)] *
                                         100) >= (histogram->counts[best] * KEEP_PERCENT))) {
    return current;
  }
  return prv_color_at(best);
}

static GColor prv_pick_accent(const Histogram *histogram, GColor background, GColor current) {
  GColor best = GColorClear;
  int32_t best_score = 0;
  int32_t current_score = 0;
  for (int i = 0; i < COLOR_COUNT; i++) {
    const GColor color = prv_color_at(i);
    if (prv_is_near(color, background)) {
      continue;
    }
    const int32_t score = histogram->counts[i] * prv_chroma(color);
    if (color.argb == current.argb) {
      current_score = score;
    }
    if (((histogram->counts[i] * 1000) >= (histogram->total * ACCENT_MIN_PERMILLE)) &&
        (score > 0) && (score >= best_score)) {
      best = color;
      best_score = score;
    }
  }
  const int32_t min_score = ((int32_t)histogram->total * ACCENT_MIN_PERMILLE) / 1000;
  const int32_t keep_score = (PBL_MAX(best_score, min_score) * KEEP_PERCENT) / 100;
  return (current_score >= PBL_MAX(keep_score, 1)) ? current : best;
}

bool peek_card_face_update(PeekCardFace *face, const GBitmap *frame) {
  // Too much for the stack of the Main task, which is the only one here
  static Histogram s_histogram;
  prv_count(&s_histogram, frame);
  if (s_histogram.total == 0) {
    return false;
  }
  const PeekCardFace previous = *face;
  face->background = prv_pick_background(&s_histogram, previous.background);
  face->accent = prv_pick_accent(&s_histogram, face->background, previous.accent);
  return !gcolor_equal(previous.background, face->background) ||
         !gcolor_equal(previous.accent, face->accent);
}

static GColor prv_progress_on(GColor fill) {
  return (prv_luminance(fill) > 190) ? GColorBlack : GColorWhite;
}

PeekCardColors peek_card_get_colors(const PeekCardFace *face, QuickViewColor color) {
  const GColor background = gcolor_is_invisible(face->background) ? GColorBlack : face->background;
  const bool is_dark_face = gcolor_equal(prv_readable_on(background), GColorWhite);
  PeekCardColors colors = {.edge = GColorClear, .ring = GColorBlack};
  switch (color) {
    case QuickViewColor_Light:
      colors.fill = GColorWhite;
      colors.edge = GColorBlack;
      break;
    case QuickViewColor_Dark:
      colors.fill = GColorDarkGray;
      break;
    case QuickViewColor_Solid:
      if (!gcolor_is_invisible(face->accent)) {
        colors.fill = face->accent;
        if (!is_dark_face && gcolor_equal(prv_readable_on(face->accent), GColorWhite)) {
          colors.ring = background;
        }
        break;
      }
      // Nothing to fill it with
      [[fallthrough]];
    case QuickViewColor_Line:
    default:
      colors.fill = background;
      colors.edge = gcolor_is_invisible(face->accent) ? prv_readable_on(background) : face->accent;
      if (is_dark_face) {
        colors.ring = background;
      }
      break;
  }
  colors.text = prv_readable_on(colors.fill);
  colors.progress = prv_progress_on(colors.fill);
  return colors;
}

#endif // TIMELINE_PEEK_CARD_SUPPORTED
