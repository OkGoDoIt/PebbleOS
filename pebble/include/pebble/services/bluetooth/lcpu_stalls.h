/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

//! Loads the count of LCPU stalls of the life of the watch, and follows the driver's from then on.
//! Call once, before Bluetooth starts.
void bt_lcpu_stalls_init(void);
