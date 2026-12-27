/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <pebble/graphics/animation/animation.h>
#include <pebble/graphics/ui/window.h>
#include <pebble/popups/timeline/peek.h>
#include <pebble/services/evented_timer.h>
#include <pebble/services/peek_widgets.h>
#include <pebble/services/timeline/timeline_layout.h>

#if TIMELINE_PEEK_CARD_SUPPORTED
//! How the content of a card is laid out. A card can open taller than it stays.
typedef struct PeekCard {
  int16_t open_y; //!< Top edge while open.
  int16_t rest_y; //!< Top edge once settled.
  uint8_t open_title_lines;
  uint8_t rest_title_lines;
  GColor badge_color;
} PeekCard;
#endif

typedef struct PeekLayout {
  TimelineLayoutInfo info;
  TimelineLayout *timeline_layout;
  TimelineItem *item;
  PeekWidgetSource source; //!< The widget source this content belongs to.
  bool icon_on_right;      //!< Icon side the layout was built for.
#if TIMELINE_PEEK_CARD_SUPPORTED
  PeekCard card;
#endif
} PeekLayout;

typedef struct TimelinePeek {
  Window window;
  Layer layout_layer;
  PeekLayout *peek_layout;
  Animation *animation; //!< Currently running animation
  //! The source of the most recently set content (the current content once any swap animation
  //! completes). PeekLayout.source tracks what is actually on screen.
  PeekWidgetSource source;
  bool exists;              //!< Whether there exists an item to show in peek.
  bool started;             //!< Whether the item has started.
  bool enabled;             //!< Whether to persistently show or hide the peek.
  bool visible;             //!< Whether the peek is visible or not.
  bool first;               //!< Whether the item is the first item in Timeline.
  bool removing_concurrent; //!< Whether the removing concurrent animation is occurring.
  bool future_empty;        //!< Whether Timeline future is empty.
#if TIMELINE_PEEK_CARD_SUPPORTED
  bool card_open;              //!< Whether the card has yet to settle.
  EventedTimerID settle_timer; //!< Settles the card once it had time to be read.
#endif
} TimelinePeek;

#if UNITTEST
TimelinePeek *timeline_peek_get_peek(void);
#endif
