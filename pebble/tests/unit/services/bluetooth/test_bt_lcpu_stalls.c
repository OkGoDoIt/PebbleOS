/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl/drivers/bt_hci/sf32lb.h>
#include <pbl/fs/fs.h>
#include <pbl/settings/settings.h>
#include <pbl/wire/wire.h>

#include <fake_pbl_malloc.h>
#include <fake_pfs.h>
#include <fake_rtc.h>
#include <fake_spi_flash.h>
#include <pbl_test.h>
#include <pebble/services/bluetooth/lcpu_stalls.h>
#include <pebble/services/bluetooth/link.h>

struct record {
  struct pbl_bt_hci_sf32lb_stalls stalls;
  uint32_t last;
};

static const struct pbl_bt_hci s_hci;
const struct pbl_bt_hci *const BT_HCI = &s_hci;

struct pbl_wire_channel bt_connection_chan;

/* The driver, counting from each boot */
static struct pbl_bt_hci_sf32lb_stalls s_stalls;
static void (*s_cb)(void);

void pbl_bt_hci_sf32lb_get_stalls(const struct pbl_bt_hci *hci,
                                  struct pbl_bt_hci_sf32lb_stalls *stalls) {
  pbl_test_assert_ptr_eq(hci, BT_HCI);
  *stalls = s_stalls;
}

void pbl_bt_hci_sf32lb_set_stall_cb(const struct pbl_bt_hci *hci, void (*cb)(void)) {
  s_cb = cb;
}

static const struct pbl_wire_subscriber *s_subscriber;

void pbl_wire_subscribe(struct pbl_wire_subscriber *sub) {
  s_subscriber = sub;
}

static bool prv_read(struct record *record) {
  struct pbl_settings_file file;
  bool found;

  pbl_test_assert_eq(pbl_settings_open(&file, "/lcpustalls", 256), 0);
  found = pbl_settings_get(&file, "stalls", 6, record, sizeof(*record)) == 0;
  pbl_settings_close(&file);

  return found;
}

static void prv_boot(void) {
  s_stalls = (struct pbl_bt_hci_sf32lb_stalls){0};
  s_cb = nullptr;
  bt_lcpu_stalls_init();
  pbl_test_assert(s_cb != nullptr);
}

PBL_TEST_SETUP(bt_lcpu_stalls) {
  fake_spi_flash_init(0, 0x1000000);
  fake_pfs_mount();
  fake_rtc_init(0, 1000);
  s_subscriber = nullptr;
}

PBL_TEST(bt_lcpu_stalls, nothing_is_stored_without_a_stall) {
  struct record record;

  prv_boot();
  pbl_test_assert(!prv_read(&record));

  pbl_test_assert(s_subscriber != nullptr);
  pbl_test_assert_ptr_eq(s_subscriber->chan, &bt_connection_chan);
  s_subscriber->fn((void *)true, nullptr);
  s_subscriber->fn((void *)false, nullptr);
  pbl_test_assert(!prv_read(&record));
}

PBL_TEST(bt_lcpu_stalls, the_count_goes_on_across_boots) {
  struct record record;

  prv_boot();
  s_stalls = (struct pbl_bt_hci_sf32lb_stalls){.stalls = 1U, .rings = 1U};
  s_cb();
  /* The driver gives its count since boot each time: it is not added twice */
  s_stalls = (struct pbl_bt_hci_sf32lb_stalls){
    .stalls = 3U,
    .taken = 1U,
    .empty = 1U,
    .recovered = 2U,
    .rings = 5U,
  };
  s_cb();
  pbl_test_assert(prv_read(&record));
  pbl_test_assert_eq(record.stalls.stalls, 3);
  pbl_test_assert_eq(record.last, 1000);

  prv_boot();
  pbl_test_assert(prv_read(&record));
  pbl_test_assert_eq(record.stalls.stalls, 3);

  fake_rtc_init(0, 2000);
  s_stalls = (struct pbl_bt_hci_sf32lb_stalls){.stalls = 1U, .recovered = 1U, .rings = 2U};
  s_cb();
  pbl_test_assert(prv_read(&record));
  pbl_test_assert_eq(record.stalls.stalls, 4);
  pbl_test_assert_eq(record.stalls.taken, 1);
  pbl_test_assert_eq(record.stalls.empty, 1);
  pbl_test_assert_eq(record.stalls.recovered, 3);
  pbl_test_assert_eq(record.stalls.rings, 7);
  pbl_test_assert_eq(record.last, 2000);
}

PBL_TEST(bt_lcpu_stalls, a_record_of_another_size_is_left_out) {
  struct pbl_settings_file file;
  const uint32_t other = 7U;
  struct record record;

  pbl_test_assert_eq(pbl_settings_open(&file, "/lcpustalls", 256), 0);
  pbl_test_assert_eq(pbl_settings_set(&file, "stalls", 6, &other, sizeof(other)), 0);
  pbl_settings_close(&file);

  prv_boot();
  s_stalls.stalls = 1U;
  s_cb();
  pbl_test_assert(prv_read(&record));
  pbl_test_assert_eq(record.stalls.stalls, 1);
}
