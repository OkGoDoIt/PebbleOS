/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <pbl/util/uuid.h>

//! Launch arguments for the Notifications app. Passed by the Quick View notification widget so
//! that opening it lands on the notification the widget was showing instead of the list.
typedef struct NotificationsAppArgs {
  //! The notification to open. UUID_INVALID (or no args at all) opens the list, as before.
  Uuid notification_id;
} NotificationsAppArgs;
