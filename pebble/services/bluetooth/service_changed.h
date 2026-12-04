/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

struct ble_gap_event;

void bt_service_changed_gap_event(const struct ble_gap_event *event);
