/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <pebble/ui/dialogs/dialog.h>

//! A dialog that shows all of `text`: the simple one with its large icon when the text fits under
//! it, else one that scrolls, with a tiny icon above the text. Select or Back dismisses either.
//! @param[out] expanded Set when the text didn't fit the simple one, so that the caller can leave
//! more time to read it. May be NULL.
Dialog *audio_companion_dialog_create(const char *name, const char *text, uint32_t large_icon,
                                      uint32_t tiny_icon, bool *expanded);
