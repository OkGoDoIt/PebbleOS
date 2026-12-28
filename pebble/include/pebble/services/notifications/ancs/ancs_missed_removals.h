/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdint.h>

#include <pbl/bluetooth/ancs.h>

//! @file
//! Dismisses the stored iOS notifications that were cleared on the phone while the watch was
//! disconnected, as iOS only tells of removals while connected.
//!
//! On subscribing to the Notification Source, iOS tells of the notifications it has. That is
//! best effort, has no end marker, and the UIDs are only promised to hold for the session. So a
//! stored notification missing from the list is only taken for cleared if all of these hold:
//! - the phone answers that its UID does not exist;
//! - no notification on the phone has its date, as it would after iOS numbered them again;
//! - another notification stored before has the same UID and date on the phone, so that both can be
//!   compared at all (same phone, same time zone).
//! Anything unexpected on the way gives up, and every notification stays.
//!
//! The session asks the phone the questions, one at a time and when it has nothing else to do.
//! Nothing is asked unless a stored notification is missing from the list.
//!
//! Main only, unless noted. Does nothing unless dismissed notifications are hidden from history.

//! The most notifications on the phone that are kept track of; with more, it gives up.
#define ANCS_MISSED_REMOVALS_MAX_ON_PHONE 128

//! The list is taken for complete when iOS has told of no existing notification for this long.
#define ANCS_MISSED_REMOVALS_LIST_TIMEOUT_MS (10 * 1000)

//! Starts over. Call right before subscribing to the sources.
//! @param ready Called when there are questions to ask.
void ancs_missed_removals_begin(void (*ready)(void));

//! The Notification Source was subscribed to: the list follows.
void ancs_missed_removals_handle_subscribed(void);

//! Gives up, if in progress: the session ended, or something went wrong with it.
void ancs_missed_removals_stop(void);

//! The phone told of a notification.
void ancs_missed_removals_handle_notification(const struct pbl_bt_ancs_notif *notif);

//! An event of the Notification Source was lost. Any task.
void ancs_missed_removals_handle_event_lost(void);

//! The date of a notification was got for another purpose: saves asking for it.
void ancs_missed_removals_handle_date(uint32_t uid, const struct pbl_bt_ancs_attr *date);

//! Gets the next notification to ask the date of. Handles the outcome if there is none left.
//! @return Whether there is one.
bool ancs_missed_removals_get_next_question(uint32_t *uid_out);

//! The phone answered a question.
//! @param status As pbl_bt_ancs_client_cb.notif_attrs has it.
//! @param date The date, null unless @p status is 0.
void ancs_missed_removals_handle_answer(uint32_t uid, int status,
                                        const struct pbl_bt_ancs_attr *date);
