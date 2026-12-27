/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "peek.h"

#include <stdbool.h>
#include <stdint.h>

#include <pebble/graphics/draw/gtypes.h>
#include <pebble/shell/prefs.h>

#if TIMELINE_PEEK_CARD_SUPPORTED

//! The colors of a watchface, as counted in its frames.
typedef struct PeekCardFace {
  GColor background;
  //! GColorClear when no color stands out.
  GColor accent;
} PeekCardFace;

typedef struct PeekCardColors {
  GColor fill;
  GColor text;
  //! The line along the top edge, GColorClear for none.
  GColor edge;
  //! The gap around the badge.
  GColor ring;
  GColor progress;
} PeekCardColors;

//! Works out how tall the card has to be for what it says.
void peek_card_init(PeekCard *card, const PeekLayout *layout);

//! Draws the card with its top edge at y.
//! @param layout The content, NULL for an empty card
//! @param open Whether to show all of the content, rather than what stays once the card settled
//! @param colors The colors to draw it with
void peek_card_draw(GContext *ctx, const PeekLayout *layout, int16_t y, bool open,
                    const PeekCardColors *colors);

//! How much of the progress arc is filled, in pixels along the rim. 0 without progress.
int16_t peek_card_get_progress_length(const PeekLayout *layout);

//! Updates the colors of the face from a frame of it. Colors stay until they have mostly left the
//! face, so the card doesn't flicker between two that are about as common.
//! @param frame The frame
//! @param[in,out] face The colors so far, background GColorClear for none yet
//! @return Whether a color changed
bool peek_card_face_update(PeekCardFace *face, const GBitmap *frame);

//! The colors of a card on a face.
PeekCardColors peek_card_get_colors(const PeekCardFace *face, QuickViewColor color);

#endif // TIMELINE_PEEK_CARD_SUPPORTED
