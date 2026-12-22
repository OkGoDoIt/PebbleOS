/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

// The decision itself, on the real notification storage, with a phone played by the test. How the
// session asks its questions is in test_ancs.c.

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <pbl/fs/fs.h>
#include <pbl/kernel/work.h>
#include <pbl/util/size.h>

#include <fake_pbl_malloc.h>
#include <fake_pfs.h>
#include <fake_rtc.h>
#include <fake_spi_flash.h>
#include <pbl_test.h>
#include <pebble/services/evented_timer.h>
#include <pebble/services/notifications/ancs/ancs_missed_removals.h>
#include <pebble/services/notifications/notification_storage.h>
#include <pebble/services/notifications/notifications.h>
#include <pebble/services/phone_call_util.h>

extern void notification_storage_reset(void);

// 2026-03-02T10:00:00
#define NOW 1772445600

// Fakes
///////////////////////////////////////////////////////////

static bool s_mirroring;

bool alerts_preferences_get_notification_dismissal_sync(void) {
  return s_mirroring;
}

PebblePhoneCaller *phone_call_util_create_caller(const char *number, const char *name) {
  return nullptr;
}

static EventedTimerCallback s_list_timer_cb;
static int s_num_timer_starts;

EventedTimerID evented_timer_register(uint32_t timeout_ms, bool repeating,
                                      EventedTimerCallback callback, void *data) {
  pbl_test_assert(s_list_timer_cb == nullptr);
  pbl_test_assert_eq(timeout_ms, ANCS_MISSED_REMOVALS_LIST_TIMEOUT_MS);
  s_list_timer_cb = callback;
  s_num_timer_starts++;
  return 1;
}

void evented_timer_cancel(EventedTimerID timer) {
  s_list_timer_cb = nullptr;
}

static int s_num_work_submitted;

bool pbl_work_submit(struct pbl_workq *q, struct pbl_work *work) {
  s_num_work_submitted++;
  work->fn(work);
  return true;
}

void main_work_call(void (*callback)(void *data), void *data) {
  callback(data);
}

static Uuid s_acted_upon[64];
static size_t s_num_acted_upon;

void notifications_handle_notification_acted_upon(Uuid *id) {
  pbl_test_assert(s_num_acted_upon < PBL_ARRAY_SIZE(s_acted_upon));
  s_acted_upon[s_num_acted_upon++] = *id;
}

// The phone
///////////////////////////////////////////////////////////

typedef struct {
  uint32_t uid;
  time_t time; // 0 for a notification without a date
} OnPhone;

static OnPhone s_phone[ANCS_MISSED_REMOVALS_MAX_ON_PHONE + 1];
static size_t s_num_on_phone;
static int s_num_questions;
static int s_answer_status_override;
static int s_num_ready;

static void prv_ready(void) {
  s_num_ready++;
}

static void prv_phone_add(uint32_t uid, time_t time) {
  s_phone[s_num_on_phone++] = (OnPhone){.uid = uid, .time = time};
}

static void prv_tell(uint32_t uid, enum pbl_bt_ancs_event event, uint8_t flags) {
  ancs_missed_removals_handle_notification(&(struct pbl_bt_ancs_notif){
    .event = event,
    .flags = flags,
    .category = PBL_BT_ANCS_CATEGORY_SOCIAL,
    .category_count = 1,
    .uid = uid,
  });
}

static void prv_subscribe(void) {
  ancs_missed_removals_begin(prv_ready);
  ancs_missed_removals_handle_subscribed();
}

static void prv_tell_list(void) {
  for (size_t i = 0; i < s_num_on_phone; i++) {
    prv_tell(s_phone[i].uid, PBL_BT_ANCS_EVENT_ADDED, PBL_BT_ANCS_FLAG_PRE_EXISTING);
  }
}

static void prv_list_timeout(void) {
  EventedTimerCallback cb = s_list_timer_cb;
  s_list_timer_cb = nullptr;
  if (cb != nullptr) {
    cb(nullptr);
  }
}

//! Answers one question, as iOS does.
static bool prv_answer_next(void) {
  uint32_t uid;
  if (!ancs_missed_removals_get_next_question(&uid)) {
    return false;
  }
  s_num_questions++;
  if (s_answer_status_override != 0) {
    ancs_missed_removals_handle_answer(uid, s_answer_status_override, nullptr);
    return true;
  }
  for (size_t i = 0; i < s_num_on_phone; i++) {
    if (s_phone[i].uid == uid) {
      uint8_t buffer[sizeof(struct pbl_bt_ancs_attr) + 16] = {};
      struct pbl_bt_ancs_attr *attr = (struct pbl_bt_ancs_attr *)buffer;
      attr->id = PBL_BT_ANCS_NOTIF_ATTR_DATE;
      if (s_phone[i].time != 0) {
        struct tm tm;
        gmtime_r(&s_phone[i].time, &tm);
        char date[16];
        strftime(date, sizeof(date), "%Y%m%dT%H%M%S", &tm);
        memcpy(attr->value, date, 15);
        attr->len = 15;
      }
      ancs_missed_removals_handle_answer(uid, 0, attr);
      return true;
    }
  }
  ancs_missed_removals_handle_answer(uid, PBL_BT_ANCS_ERR_INVALID_PARAMETER, nullptr);
  return true;
}

static void prv_answer_all(void) {
  while (prv_answer_next()) {
  }
}

//! Everything from subscribing to the end.
static void prv_reconnect(void) {
  prv_subscribe();
  prv_tell_list();
  prv_list_timeout();
  prv_answer_all();
}

// The watch
///////////////////////////////////////////////////////////

static Attribute s_attributes[] = {
  {.id = AttributeIdTitle, .cstring = "Dana"},
  {.id = AttributeIdBody, .cstring = "See you at the trailhead"},
};

static Uuid prv_store(uint8_t id, uint32_t uid, time_t time, bool ios) {
  TimelineItem item = {
    .header =
        {
          .id = {id},
          .type = TimelineItemTypeNotification,
          .layout = LayoutIdNotification,
          .ancs_uid = uid,
          .ancs_notif = ios,
          .timestamp = time,
        },
    .attr_list = {.num_attributes = PBL_ARRAY_SIZE(s_attributes), .attributes = s_attributes},
  };
  notification_storage_store(&item);
  return item.header.id;
}

static bool prv_is_dismissed(Uuid id) {
  uint8_t status;
  // Never deleted: only hidden, as when the phone tells of a removal
  pbl_test_assert(notification_storage_get_status(&id, &status));
  bool told = false;
  for (size_t i = 0; i < s_num_acted_upon; i++) {
    told = told || uuid_equal(&s_acted_upon[i], &id);
  }
  const bool dismissed = (status & TimelineItemStatusDismissed) != 0;
  pbl_test_assert_eq(told, dismissed);
  return dismissed;
}

PBL_TEST_SETUP(ancs_missed_removals) {
  fake_spi_flash_init(0, 0x1000000);
  fake_pfs_mount();
  pbl_fs_format("/");
  notification_storage_reset();
  fake_rtc_init(0, NOW);
  s_mirroring = true;
  s_list_timer_cb = nullptr;
  s_num_timer_starts = 0;
  s_num_work_submitted = 0;
  s_num_acted_upon = 0;
  s_num_on_phone = 0;
  s_num_questions = 0;
  s_answer_status_override = 0;
  s_num_ready = 0;
}

PBL_TEST_TEARDOWN(ancs_missed_removals) {
  ancs_missed_removals_stop();
  pbl_test_assert(s_list_timer_cb == nullptr);
}

// Tests
///////////////////////////////////////////////////////////

PBL_TEST(ancs_missed_removals, cleared_while_away_goes_and_the_rest_stays) {
  const Uuid still_there = prv_store(1, 10, NOW - 300, true);
  const Uuid cleared = prv_store(2, 11, NOW - 200, true);
  const Uuid android = prv_store(3, 0, NOW - 200, false);
  const Uuid other_source = prv_store(4, 11, NOW - 200, false);
  prv_phone_add(10, NOW - 300);

  prv_reconnect();

  pbl_test_assert(prv_is_dismissed(cleared));
  pbl_test_assert(!prv_is_dismissed(still_there));
  pbl_test_assert(!prv_is_dismissed(android));
  pbl_test_assert(!prv_is_dismissed(other_source));
  pbl_test_assert_eq(s_num_questions, 2);
}

PBL_TEST(ancs_missed_removals, asks_nothing_when_nothing_is_missing) {
  prv_store(1, 10, NOW - 300, true);
  for (uint32_t i = 0; i < 50; i++) {
    prv_phone_add(10 + i, NOW - 300);
  }

  prv_reconnect();

  pbl_test_assert_eq(s_num_ready, 0);
  pbl_test_assert_eq(s_num_questions, 0);
}

PBL_TEST(ancs_missed_removals, dates_already_got_are_not_asked_for) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid cleared = prv_store(2, 11, NOW - 200, true);
  prv_phone_add(10, NOW - 300);

  prv_subscribe();
  prv_tell_list();
  uint8_t buffer[sizeof(struct pbl_bt_ancs_attr) + 15] = {PBL_BT_ANCS_NOTIF_ATTR_DATE, 15};
  struct tm tm;
  const time_t time = NOW - 300;
  gmtime_r(&time, &tm);
  char date[16];
  strftime(date, sizeof(date), "%Y%m%dT%H%M%S", &tm);
  memcpy(((struct pbl_bt_ancs_attr *)buffer)->value, date, 15);
  ancs_missed_removals_handle_date(10, (struct pbl_bt_ancs_attr *)buffer);
  prv_list_timeout();
  prv_answer_all();

  pbl_test_assert_eq(s_num_questions, 1);
  pbl_test_assert(prv_is_dismissed(cleared));
}

PBL_TEST(ancs_missed_removals, new_during_the_list_and_after_it) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid cleared = prv_store(2, 11, NOW - 200, true);
  prv_phone_add(10, NOW - 300);

  prv_subscribe();
  prv_tell_list();
  const Uuid during = prv_store(3, 12, NOW, true);
  prv_phone_add(12, NOW);
  prv_tell(12, PBL_BT_ANCS_EVENT_ADDED, 0);
  prv_list_timeout();
  const Uuid after = prv_store(4, 13, NOW + 1, true);
  prv_phone_add(13, NOW + 1);
  prv_tell(13, PBL_BT_ANCS_EVENT_ADDED, 0);
  prv_answer_all();

  pbl_test_assert(prv_is_dismissed(cleared));
  pbl_test_assert(!prv_is_dismissed(during));
  pbl_test_assert(!prv_is_dismissed(after));
}

// The one new since is no proof that older ones can be compared
PBL_TEST(ancs_missed_removals, only_a_new_one_on_the_phone_keeps_all) {
  const Uuid stored = prv_store(1, 10, NOW - 300, true);

  prv_subscribe();
  const Uuid during = prv_store(2, 11, NOW, true);
  prv_phone_add(11, NOW);
  prv_tell(11, PBL_BT_ANCS_EVENT_ADDED, 0);
  prv_list_timeout();
  prv_answer_all();

  pbl_test_assert(!prv_is_dismissed(stored));
  pbl_test_assert(!prv_is_dismissed(during));
}

PBL_TEST(ancs_missed_removals, removal_during_the_list_or_the_questions) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid removed_live = prv_store(2, 11, NOW - 200, true);
  const Uuid cleared = prv_store(3, 12, NOW - 100, true);
  prv_phone_add(10, NOW - 300);
  prv_phone_add(13, NOW - 50);

  prv_subscribe();
  prv_tell(11, PBL_BT_ANCS_EVENT_ADDED, PBL_BT_ANCS_FLAG_PRE_EXISTING);
  prv_tell_list();
  prv_tell(11, PBL_BT_ANCS_EVENT_REMOVED, 0);
  prv_list_timeout();
  // Removed between the list and its question; the event comes later
  s_num_on_phone--;
  prv_answer_all();
  prv_tell(13, PBL_BT_ANCS_EVENT_REMOVED, 0);

  // Left to the event itself
  pbl_test_assert(!prv_is_dismissed(removed_live));
  pbl_test_assert(prv_is_dismissed(cleared));
}

PBL_TEST(ancs_missed_removals, too_many_on_the_phone_keeps_all) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid cleared = prv_store(2, 5, NOW - 200, true);
  for (uint32_t i = 0; i < ANCS_MISSED_REMOVALS_MAX_ON_PHONE; i++) {
    prv_phone_add(10 + i, NOW - 300);
  }
  prv_reconnect();
  pbl_test_assert(prv_is_dismissed(cleared));

  const Uuid cleared_later = prv_store(3, 6, NOW - 100, true);
  prv_phone_add(1000, NOW - 300);
  prv_reconnect();
  pbl_test_assert(!prv_is_dismissed(cleared_later));
}

PBL_TEST(ancs_missed_removals, lost_event_keeps_all) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid stored = prv_store(2, 11, NOW - 200, true);
  prv_phone_add(10, NOW - 300);

  prv_subscribe();
  prv_tell_list();
  ancs_missed_removals_handle_event_lost();
  prv_list_timeout();
  prv_answer_all();
  pbl_test_assert_eq(s_num_questions, 0);
  pbl_test_assert(!prv_is_dismissed(stored));

  // The next connection starts afresh
  prv_reconnect();
  pbl_test_assert(prv_is_dismissed(stored));
}

PBL_TEST(ancs_missed_removals, early_disconnect_and_quick_reconnect) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid cleared = prv_store(2, 11, NOW - 200, true);
  prv_phone_add(10, NOW - 300);

  // While listing
  prv_subscribe();
  prv_tell_list();
  ancs_missed_removals_stop();
  prv_list_timeout();
  prv_answer_all();
  // Between two questions
  prv_subscribe();
  prv_tell_list();
  prv_list_timeout();
  pbl_test_assert(prv_answer_next());
  ancs_missed_removals_stop();
  prv_answer_all();
  pbl_test_assert(!prv_is_dismissed(cleared));

  // Subscribed twice without an end in between
  prv_subscribe();
  prv_reconnect();
  pbl_test_assert(prv_is_dismissed(cleared));
}

PBL_TEST(ancs_missed_removals, never_subscribed_keeps_all) {
  const Uuid stored = prv_store(1, 10, NOW - 300, true);

  ancs_missed_removals_begin(prv_ready);
  prv_tell(12, PBL_BT_ANCS_EVENT_ADDED, PBL_BT_ANCS_FLAG_PRE_EXISTING);
  pbl_test_assert_eq(s_num_timer_starts, 0);
  prv_answer_all();
  pbl_test_assert(!prv_is_dismissed(stored));
}

// iOS numbered its notifications again, e.g. after a restart
PBL_TEST(ancs_missed_removals, renumbered_keeps_all) {
  const Uuid first = prv_store(1, 100, NOW - 300, true);
  const Uuid second = prv_store(2, 101, NOW - 200, true);
  prv_phone_add(1, NOW - 300);
  prv_phone_add(2, NOW - 200);
  prv_reconnect();
  pbl_test_assert(!prv_is_dismissed(first));
  pbl_test_assert(!prv_is_dismissed(second));

  // One cleared as well: with no other that matches, it is not told apart
  s_num_on_phone = 1;
  prv_reconnect();
  pbl_test_assert(!prv_is_dismissed(first));
  pbl_test_assert(!prv_is_dismissed(second));
}

// Some UIDs came out the same after a restart, others belong to something else now
PBL_TEST(ancs_missed_removals, reused_uids_keep_what_is_still_there) {
  const Uuid same = prv_store(1, 0, NOW - 500, true);
  const Uuid moved_to_reused = prv_store(2, 3, NOW - 300, true);
  const Uuid moved_to_free = prv_store(3, 4, NOW - 200, true);
  const Uuid cleared = prv_store(4, 5, NOW - 100, true);
  const Uuid reused = prv_store(5, 2, NOW - 400, true);
  prv_phone_add(0, NOW - 500);
  prv_phone_add(1, NOW - 200);
  prv_phone_add(2, NOW - 300);

  prv_reconnect();

  pbl_test_assert(!prv_is_dismissed(same));
  pbl_test_assert(!prv_is_dismissed(moved_to_reused));
  pbl_test_assert(!prv_is_dismissed(moved_to_free));
  // Its UID exists: cleared or not, it stays
  pbl_test_assert(!prv_is_dismissed(reused));
  pbl_test_assert(prv_is_dismissed(cleared));
}

// A notification without a date could be any of the stored ones
PBL_TEST(ancs_missed_removals, unknown_one_without_date_keeps_all) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid stored = prv_store(2, 11, NOW - 200, true);
  prv_phone_add(10, NOW - 300);
  prv_phone_add(12, 0);
  prv_reconnect();
  pbl_test_assert(!prv_is_dismissed(stored));

  // Unless it is stored by that UID
  s_phone[1].uid = 13;
  prv_store(3, 13, NOW - 100, true);
  prv_reconnect();
  pbl_test_assert(prv_is_dismissed(stored));
}

// Dates are local times: in another time zone, none matches
PBL_TEST(ancs_missed_removals, other_time_zone_keeps_all) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid stored = prv_store(2, 11, NOW - 200, true);
  prv_phone_add(10, NOW - 300 + 3600);
  prv_reconnect();
  pbl_test_assert(!prv_is_dismissed(stored));
}

// Daylight saving time began or ended since the first was stored, and it has another UID now
PBL_TEST(ancs_missed_removals, clock_change_keeps_what_is_still_there) {
  const Uuid before_change = prv_store(1, 100, NOW - 7200, true);
  const Uuid cleared = prv_store(2, 101, NOW - 7100, true);
  prv_store(3, 2, NOW - 100, true);
  prv_phone_add(1, NOW - 7200 + 3600);
  prv_phone_add(2, NOW - 100);
  prv_reconnect();
  pbl_test_assert(!prv_is_dismissed(before_change));
  pbl_test_assert(prv_is_dismissed(cleared));
}

PBL_TEST(ancs_missed_removals, none_on_the_phone_keeps_all) {
  const Uuid stored = prv_store(1, 10, NOW - 300, true);
  prv_reconnect();
  pbl_test_assert_eq(s_num_questions, 0);
  pbl_test_assert(!prv_is_dismissed(stored));
}

PBL_TEST(ancs_missed_removals, does_nothing_without_mirroring) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid stored = prv_store(2, 11, NOW - 200, true);
  prv_phone_add(10, NOW - 300);
  s_mirroring = false;
  prv_reconnect();
  pbl_test_assert_eq(s_num_timer_starts, 0);
  pbl_test_assert_eq(s_num_questions, 0);
  pbl_test_assert(!prv_is_dismissed(stored));

  // Turned off on the way
  s_mirroring = true;
  prv_subscribe();
  prv_tell_list();
  prv_list_timeout();
  pbl_test_assert(prv_answer_next());
  s_mirroring = false;
  prv_answer_all();
  pbl_test_assert(!prv_is_dismissed(stored));
}

PBL_TEST(ancs_missed_removals, incomplete_list_keeps_all) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid not_told = prv_store(2, 11, NOW - 200, true);
  const Uuid cleared = prv_store(3, 12, NOW - 100, true);
  prv_phone_add(10, NOW - 300);

  // The phone has it, but did not tell
  prv_subscribe();
  prv_tell_list();
  prv_list_timeout();
  prv_phone_add(11, NOW - 200);
  prv_answer_all();
  pbl_test_assert(!prv_is_dismissed(not_told));
  pbl_test_assert(!prv_is_dismissed(cleared));

  // It tells late
  s_num_on_phone = 1;
  prv_subscribe();
  prv_tell_list();
  prv_list_timeout();
  prv_tell(11, PBL_BT_ANCS_EVENT_ADDED, PBL_BT_ANCS_FLAG_PRE_EXISTING);
  prv_answer_all();
  pbl_test_assert(!prv_is_dismissed(not_told));
  pbl_test_assert(!prv_is_dismissed(cleared));
}

// Each one told of puts the end of the list off
PBL_TEST(ancs_missed_removals, slow_list) {
  prv_store(1, 10, NOW - 300, true);
  prv_phone_add(10, NOW - 300);
  prv_phone_add(11, NOW - 200);
  prv_subscribe();
  pbl_test_assert_eq(s_num_timer_starts, 1);
  prv_tell_list();
  pbl_test_assert_eq(s_num_timer_starts, 3);
  prv_tell(12, PBL_BT_ANCS_EVENT_ADDED, 0);
  pbl_test_assert_eq(s_num_timer_starts, 3);
}

PBL_TEST(ancs_missed_removals, error_answer_keeps_all) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid stored = prv_store(2, 11, NOW - 200, true);
  prv_phone_add(10, NOW - 300);
  const int statuses[] = {0x03, 0xA0, 0x0E, -EIO, -ENOTCONN, -EBADMSG};
  for (size_t i = 0; i < PBL_ARRAY_SIZE(statuses); i++) {
    s_num_questions = 0;
    s_answer_status_override = statuses[i];
    prv_reconnect();
    pbl_test_assert_eq(s_num_questions, 1);
    pbl_test_assert(!prv_is_dismissed(stored));
  }
}

PBL_TEST(ancs_missed_removals, out_of_memory_keeps_all) {
  prv_store(1, 10, NOW - 300, true);
  const Uuid stored = prv_store(2, 11, NOW - 200, true);
  prv_phone_add(10, NOW - 300);
  fake_malloc_set_largest_free_block(1000);
  prv_reconnect();
  fake_malloc_set_largest_free_block(~0);
  pbl_test_assert_eq(s_num_questions, 0);
  pbl_test_assert(!prv_is_dismissed(stored));
}

// Screens showing them get to handle each before the next
PBL_TEST(ancs_missed_removals, many_go_one_per_run_of_main) {
  prv_store(1, 10, NOW - 3000, true);
  prv_phone_add(10, NOW - 3000);
  Uuid cleared[40];
  for (uint32_t i = 0; i < PBL_ARRAY_SIZE(cleared); i++) {
    cleared[i] = prv_store(2 + i, 100 + i, NOW - 2000 + i, true);
  }

  prv_reconnect();

  for (uint32_t i = 0; i < PBL_ARRAY_SIZE(cleared); i++) {
    pbl_test_assert(prv_is_dismissed(cleared[i]));
  }
  pbl_test_assert_eq(s_num_acted_upon, PBL_ARRAY_SIZE(cleared));
  pbl_test_assert_eq(s_num_work_submitted, PBL_ARRAY_SIZE(cleared));

  // Nothing left to do on the next connection
  s_num_questions = 0;
  prv_reconnect();
  pbl_test_assert_eq(s_num_questions, 0);
}
