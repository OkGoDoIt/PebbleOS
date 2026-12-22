/* SPDX-License-Identifier: Apache-2.0 */

// pbl_settings_transaction(): the whole old or new file survives a refusal or a power loss.

#include <errno.h>
#include <setjmp.h>
#include <string.h>

#include <pbl/settings/settings.h>

#include <fake_pfs.h>
#include <fake_rtc.h>
#include <fake_spi_flash.h>
#include <pbl_test.h>
#include <stubs_pbl_malloc.h>

PBL_TEST_SETUP(settings_transaction) {
  fake_spi_flash_init(0, 0x1000000);
  fake_pfs_mount();
}

static int prv_refused_transaction(struct pbl_settings_file *old,
                                   struct pbl_settings_file *replacement, void *data) {
  uint32_t key = 1, changed = 99;
  pbl_test_assert_ok(pbl_settings_set(replacement, &key, sizeof(key), &changed, sizeof(changed)));
  return -ENOSPC;
}

PBL_TEST(settings_transaction, failed_transaction_preserves_original_after_reopen) {
  struct pbl_settings_file file;
  uint32_t key = 1, original = 42, read = 0;
  pbl_test_assert_ok(pbl_settings_open(&file, "/test-transaction", 4096));
  pbl_test_assert_ok(pbl_settings_set(&file, &key, sizeof(key), &original, sizeof(original)));
  pbl_test_assert_eq(pbl_settings_transaction(&file, prv_refused_transaction, NULL), -ENOSPC);
  pbl_test_assert_ok(pbl_settings_get(&file, &key, sizeof(key), &read, sizeof(read)));
  pbl_test_assert_eq(read, original);
  pbl_settings_close(&file);
  pbl_test_assert_ok(pbl_settings_open(&file, "/test-transaction", 4096));
  pbl_test_assert_ok(pbl_settings_get(&file, &key, sizeof(key), &read, sizeof(read)));
  pbl_test_assert_eq(read, original);
  pbl_settings_close(&file);
}

typedef struct {
  int after_bytes;
  jmp_buf recovery;
} TransactionPowerLoss;

static int prv_power_loss_transaction(struct pbl_settings_file *old,
                                      struct pbl_settings_file *replacement, void *data) {
  TransactionPowerLoss *test = data;
  uint32_t key = 1, changed = 99;
  pbl_test_assert_ok(pbl_settings_set(replacement, &key, sizeof(key), &changed, sizeof(changed)));
  fake_spi_flash_force_future_failure(test->after_bytes, &test->recovery);
  return 0;
}

PBL_TEST(settings_transaction, transaction_commit_survives_power_loss) {
  // Interrupt every byte of the prepare/delete/promote sequence. On reboot,
  // the whole old or new value must survive, including the original-delete window.
  extern void pfs_reset_all_state(void);
  for (int after_bytes = 0; after_bytes < 40; ++after_bytes) {
    fake_spi_flash_init(0, 0x1000000);
    pfs_reset_all_state();
    fake_pfs_mount();
    struct pbl_settings_file file;
    uint32_t key = 1, value = 42;
    pbl_test_assert_ok(pbl_settings_open(&file, "/power-loss", 4096));
    pbl_test_assert_ok(pbl_settings_set(&file, &key, sizeof(key), &value, sizeof(value)));
    TransactionPowerLoss test = {.after_bytes = after_bytes};
    if (setjmp(test.recovery) == 0) {
      pbl_test_assert_ok(pbl_settings_transaction(&file, prv_power_loss_transaction, &test));
      pbl_settings_close(&file);
    }
    fake_spi_flash_force_future_failure(0, NULL);
    pfs_reset_all_state();
    fake_pfs_mount();
    extern void pfs_reboot_cleanup(void);
    pfs_reboot_cleanup();
    pbl_test_assert_ok(pbl_settings_open(&file, "/power-loss", 4096));
    pbl_test_assert_ok(pbl_settings_get(&file, &key, sizeof(key), &value, sizeof(value)));
    pbl_test_assert(value == 42 || value == 99);
    pbl_settings_close(&file);
  }
}
