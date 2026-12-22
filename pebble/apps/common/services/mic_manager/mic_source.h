/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <pebble/services/mic_manager.h>

//! Records from the board microphone and hands frames of @p buffer_len samples to @p handler on
//! SysWorkq. The buffer is owned by the source until mic_source_stop() returns.
bool mic_source_start(MicDataHandlerCB handler, void *context, int16_t *buffer, size_t buffer_len);

//! As mic_source_start(), recording @p channels microphones: 2 interleaves both, the one mono
//! records first. @p buffer_len counts the samples of every channel, so it is a multiple of it.
bool mic_source_start_channels(MicDataHandlerCB handler, void *context, int16_t *buffer,
                               size_t buffer_len, uint8_t channels);

//! Stops recording. No handler runs once it returns.
void mic_source_stop(void);
