/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <pbl/wire/wire.h>

#include <pebble/applib/music_service.h>

typedef struct MusicServiceState {
  MusicServiceEventHandler handler;

  struct pbl_wire_subscriber subscriber;
} MusicServiceState;

void music_service_state_init(MusicServiceState *state);
