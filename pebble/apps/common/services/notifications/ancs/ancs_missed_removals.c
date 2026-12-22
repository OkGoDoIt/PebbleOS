/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>

#include <pbl/kernel/malloc.h>
#include <pbl/kernel/work.h>
#include <pbl/logging/logging.h>
#include <pbl/util/units.h>

#include <pebble/core/event_loop.h>
#include <pebble/services/evented_timer.h>
#include <pebble/services/notifications/alerts_preferences_private.h>
#include <pebble/services/notifications/ancs/ancs_missed_removals.h>
#include <pebble/services/notifications/ancs/ancs_notifications_util.h>
#include <pebble/services/notifications/notification_storage.h>
#include <pebble/services/notifications/notifications.h>

PBL_LOG_MODULE_DECLARE(service_notifications, CONFIG_SERVICE_NOTIFICATIONS_LOG_LEVEL);

// Values of PhoneEntry.time that are no date
#define TIME_NOT_ASKED 0
#define TIME_NONE      UINT32_MAX

//! A notification the phone has.
typedef struct {
  uint32_t uid;
  uint32_t time;
} PhoneEntry;

typedef enum {
  //! On the phone, or handled otherwise.
  StoredStateKept,
  //! Not in the list: the phone is to be asked for it.
  StoredStateMissing,
  //! The phone answered that it does not exist.
  StoredStateGone,
} StoredState;

//! A notification stored before subscribing.
typedef struct {
  uint32_t uid;
  uint32_t time;
  StoredState state;
} StoredEntry;

typedef enum {
  PhaseListing,
  PhaseAsking,
  PhaseRemoving,
} Phase;

typedef struct {
  Phase phase;
  void (*ready)(void);
  EventedTimerID list_timer;
  uint16_t num_removed;
  uint16_t num_on_phone;
  PhoneEntry on_phone[ANCS_MISSED_REMOVALS_MAX_ON_PHONE];
  uint16_t max_stored;
  uint16_t num_stored;
  StoredEntry stored[];
} MissedRemovals;

//! Null when not in progress.
static MissedRemovals *s_missed;

//! Set from the host task.
static atomic_bool s_event_lost;

// -----------------------------------------------------------------------------
// Entries

static PhoneEntry *prv_find_on_phone(uint32_t uid) {
  for (uint16_t i = 0; i < s_missed->num_on_phone; i++) {
    if (s_missed->on_phone[i].uid == uid) {
      return &s_missed->on_phone[i];
    }
  }
  return nullptr;
}

static void prv_forget_on_phone(PhoneEntry *entry) {
  *entry = s_missed->on_phone[--s_missed->num_on_phone];
}

static bool prv_is_stored(uint32_t uid) {
  for (uint16_t i = 0; i < s_missed->num_stored; i++) {
    if (s_missed->stored[i].uid == uid) {
      return true;
    }
  }
  return false;
}

//! Dates are local times, read with the offset from UTC in force now: those of the same
//! notification differ by an hour if daylight saving time began or ended in between.
static bool prv_is_same_date(uint32_t a, uint32_t b) {
  const uint32_t difference = (a > b) ? (a - b) : (b - a);
  return (difference == 0) || (difference == PBL_SEC_PER_HOUR);
}

//! Whether it does not exist by its UID, nor, as far as known, by another one.
static bool prv_is_cleared(const StoredEntry *stored) {
  if (stored->state != StoredStateGone) {
    return false;
  }
  for (uint16_t i = 0; i < s_missed->num_on_phone; i++) {
    if (prv_is_same_date(s_missed->on_phone[i].time, stored->time)) {
      return false;
    }
  }
  return true;
}

static StoredEntry *prv_find_cleared(void) {
  for (uint16_t i = 0; i < s_missed->num_stored; i++) {
    if (prv_is_cleared(&s_missed->stored[i])) {
      return &s_missed->stored[i];
    }
  }
  return nullptr;
}

//! Whether what the phone has can be compared to what is stored.
static bool prv_is_comparable(void) {
  bool comparable = false;
  for (uint16_t i = 0; i < s_missed->num_on_phone; i++) {
    const PhoneEntry *entry = &s_missed->on_phone[i];
    if (entry->time == TIME_NONE) {
      if (!prv_is_stored(entry->uid)) {
        // It could be any of the stored ones, by another UID
        return false;
      }
      continue;
    }
    for (uint16_t j = 0; j < s_missed->num_stored; j++) {
      if ((s_missed->stored[j].uid == entry->uid) && (s_missed->stored[j].time == entry->time)) {
        comparable = true;
      }
    }
  }
  return comparable;
}

// -----------------------------------------------------------------------------
// Start and end

static bool prv_is_kept_in_step(const SerializedTimelineItemHeader *header) {
  return header->common.ancs_notif &&
         !(header->common.status & (TimelineItemStatusActioned | TimelineItemStatusDismissed));
}

static bool prv_count_stored_cb(void *data, SerializedTimelineItemHeader *header) {
  uint16_t *count = data;
  if (prv_is_kept_in_step(header)) {
    (*count)++;
  }
  return true;
}

static bool prv_add_stored_cb(void *data, SerializedTimelineItemHeader *header) {
  MissedRemovals *missed = data;
  if (prv_is_kept_in_step(header)) {
    missed->stored[missed->num_stored++] = (StoredEntry){
      .uid = header->common.ancs_uid,
      .time = (uint32_t)header->common.timestamp,
      .state = StoredStateKept,
    };
  }
  return missed->num_stored < missed->max_stored;
}

static void prv_give_up(const char *reason) {
  PBL_LOG_INFO("Keeping stored iOS notifications: %s", reason);
  ancs_missed_removals_stop();
}

void ancs_missed_removals_stop(void) {
  if (s_missed == nullptr) {
    return;
  }
  if (s_missed->list_timer != EVENTED_TIMER_INVALID_ID) {
    evented_timer_cancel(s_missed->list_timer);
  }
  pbl_free(s_missed);
  s_missed = nullptr;
}

void ancs_missed_removals_begin(void (*ready)(void)) {
  ancs_missed_removals_stop();
  atomic_store(&s_event_lost, false);

  if (!alerts_preferences_get_notification_dismissal_sync()) {
    return;
  }

  uint16_t num_stored = 0;
  notification_storage_iterate(prv_count_stored_cb, &num_stored);
  if (num_stored == 0) {
    return;
  }

  s_missed = pbl_zalloc(sizeof(*s_missed) + num_stored * sizeof(s_missed->stored[0]));
  if (s_missed == nullptr) {
    PBL_LOG_WRN("No memory to look for iOS notifications cleared while away");
    return;
  }
  s_missed->ready = ready;
  s_missed->max_stored = num_stored;
  notification_storage_iterate(prv_add_stored_cb, s_missed);
}

// -----------------------------------------------------------------------------
// List of the notifications on the phone

static void prv_list_complete(void *unused) {
  if (s_missed == nullptr) {
    return;
  }
  s_missed->list_timer = EVENTED_TIMER_INVALID_ID;

  if (s_missed->num_on_phone == 0) {
    prv_give_up("none on the phone");
    return;
  }

  bool any_missing = false;
  for (uint16_t i = 0; i < s_missed->num_stored; i++) {
    StoredEntry *entry = &s_missed->stored[i];
    if (prv_find_on_phone(entry->uid) == nullptr) {
      entry->state = StoredStateMissing;
      any_missing = true;
    }
  }
  if (!any_missing) {
    ancs_missed_removals_stop();
    return;
  }

  s_missed->phase = PhaseAsking;
  s_missed->ready();
}

static void prv_restart_list_timer(void) {
  if (s_missed->list_timer != EVENTED_TIMER_INVALID_ID) {
    evented_timer_cancel(s_missed->list_timer);
  }
  s_missed->list_timer = evented_timer_register(ANCS_MISSED_REMOVALS_LIST_TIMEOUT_MS, false,
                                                prv_list_complete, nullptr);
}

void ancs_missed_removals_handle_subscribed(void) {
  if ((s_missed != nullptr) && (s_missed->phase == PhaseListing)) {
    prv_restart_list_timer();
  }
}

void ancs_missed_removals_handle_event_lost(void) {
  atomic_store(&s_event_lost, true);
}

void ancs_missed_removals_handle_notification(const struct pbl_bt_ancs_notif *notif) {
  if (s_missed == nullptr) {
    return;
  }

  PhoneEntry *entry = prv_find_on_phone(notif->uid);

  if (notif->event == PBL_BT_ANCS_EVENT_REMOVED) {
    // The stored one is dismissed by the event itself
    if (entry != nullptr) {
      prv_forget_on_phone(entry);
    }
    for (uint16_t i = 0; i < s_missed->num_stored; i++) {
      if (s_missed->stored[i].uid == notif->uid) {
        s_missed->stored[i] = s_missed->stored[--s_missed->num_stored];
        i--;
      }
    }
    return;
  }

  const bool pre_existing = (notif->flags & PBL_BT_ANCS_FLAG_PRE_EXISTING) != 0;

  if (s_missed->phase != PhaseListing) {
    // One that arrives now does not matter, unless it should have been in the list
    if ((entry == nullptr) && (pre_existing || (notif->event == PBL_BT_ANCS_EVENT_MODIFIED) ||
                               prv_is_stored(notif->uid))) {
      prv_give_up("told of more after the list");
    }
    return;
  }

  if (entry == nullptr) {
    if (s_missed->num_on_phone >= ANCS_MISSED_REMOVALS_MAX_ON_PHONE) {
      prv_give_up("too many on the phone");
      return;
    }
    entry = &s_missed->on_phone[s_missed->num_on_phone++];
    entry->uid = notif->uid;
  }
  entry->time = TIME_NOT_ASKED;

  // Not before the subscription is confirmed, which may come after the first of the list
  if (pre_existing && (s_missed->list_timer != EVENTED_TIMER_INVALID_ID)) {
    prv_restart_list_timer();
  }
}

// -----------------------------------------------------------------------------
// Questions

static void prv_remove_next_main_cb(void *unused);

static void prv_remove_next_work(struct pbl_work *work) {
  main_work_call(prv_remove_next_main_cb, nullptr);
}

static PBL_WORK_DEFINE(s_remove_next_work, prv_remove_next_work);

//! Finds the notification of a StoredEntry again.
typedef struct {
  const StoredEntry *entry;
  bool found;
  Uuid id;
} FindContext;

static bool prv_find_stored_cb(void *data, SerializedTimelineItemHeader *header) {
  FindContext *context = data;
  if (prv_is_kept_in_step(header) && (header->common.ancs_uid == context->entry->uid) &&
      ((uint32_t)header->common.timestamp == context->entry->time)) {
    context->id = header->common.id;
    context->found = true;
  }
  return !context->found;
}

//! Removes one notification per run of Main, so that screens showing them keep up.
static void prv_remove_next_main_cb(void *unused) {
  if ((s_missed == nullptr) || (s_missed->phase != PhaseRemoving)) {
    return;
  }

  StoredEntry *entry = prv_find_cleared();
  if ((entry == nullptr) || !alerts_preferences_get_notification_dismissal_sync()) {
    PBL_LOG_INFO("Dismissed %" PRIu16 " iOS notifications cleared while away",
                 s_missed->num_removed);
    ancs_missed_removals_stop();
    return;
  }

  FindContext context = {.entry = entry};
  notification_storage_iterate(prv_find_stored_cb, &context);
  if (context.found) {
    // As when the phone tells of the removal
    notification_storage_set_status(&context.id, TimelineItemStatusDismissed);
    notifications_handle_notification_acted_upon(&context.id);
    s_missed->num_removed++;
  }
  entry->state = StoredStateKept;

  // From the system work queue, so that Main first gets through what this leads to
  pbl_work_submit(&pbl_sys_workq, &s_remove_next_work);
}

bool ancs_missed_removals_get_next_question(uint32_t *uid_out) {
  if ((s_missed == nullptr) || (s_missed->phase != PhaseAsking)) {
    return false;
  }

  if (atomic_load(&s_event_lost)) {
    prv_give_up("an event was lost");
    return false;
  }

  for (uint16_t i = 0; i < s_missed->num_stored; i++) {
    if (s_missed->stored[i].state == StoredStateMissing) {
      *uid_out = s_missed->stored[i].uid;
      return true;
    }
  }

  // No need to know the other dates once every one that was missing turned up
  if (prv_find_cleared() == nullptr) {
    ancs_missed_removals_stop();
    return false;
  }

  for (uint16_t i = 0; i < s_missed->num_on_phone; i++) {
    if (s_missed->on_phone[i].time == TIME_NOT_ASKED) {
      *uid_out = s_missed->on_phone[i].uid;
      return true;
    }
  }

  if (!prv_is_comparable()) {
    prv_give_up("no known one on the phone to compare with");
    return false;
  }

  s_missed->phase = PhaseRemoving;
  prv_remove_next_main_cb(nullptr);
  return false;
}

void ancs_missed_removals_handle_date(uint32_t uid, const struct pbl_bt_ancs_attr *date) {
  if (s_missed == nullptr) {
    return;
  }
  PhoneEntry *entry = prv_find_on_phone(uid);
  if (entry == nullptr) {
    return;
  }
  const time_t time = (date != nullptr) ? ancs_notifications_util_parse_timestamp(date) : 0;
  entry->time = (time != 0) ? (uint32_t)time : TIME_NONE;
}

void ancs_missed_removals_handle_answer(uint32_t uid, int status,
                                        const struct pbl_bt_ancs_attr *date) {
  if ((s_missed == nullptr) || (s_missed->phase != PhaseAsking)) {
    return;
  }

  const bool exists = (status != PBL_BT_ANCS_ERR_INVALID_PARAMETER);

  if (exists && (status != 0) && (status != -EBADMSG) && (status != -ENOBUFS)) {
    prv_give_up("no answer");
    return;
  }

  PhoneEntry *entry = prv_find_on_phone(uid);
  if (entry != nullptr) {
    if (exists) {
      ancs_missed_removals_handle_date(uid, date);
    } else {
      // Removed since
      prv_forget_on_phone(entry);
    }
    return;
  }

  if (exists) {
    if (prv_is_stored(uid)) {
      prv_give_up("the list was incomplete");
    }
    return;
  }
  // More than one may have it, from before iOS numbered them again
  for (uint16_t i = 0; i < s_missed->num_stored; i++) {
    if (s_missed->stored[i].uid == uid) {
      s_missed->stored[i].state = StoredStateGone;
    }
  }
}
