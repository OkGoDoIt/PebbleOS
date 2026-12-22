/* SPDX-License-Identifier: Apache-2.0 */

#include "fake_pfs.h"
#include "fake_rtc.h"
#include "fake_spi_flash.h"
#include "stubs_logging.h"
#include "stubs_pbl_malloc.h"

#include <string.h>

#include <pbl_test.h>
#include <pebble/services/audio_companion/auth.h>

static const uint8_t s_receiver_a[AUDIO_COMPANION_RECEIVER_ID_BYTES] = {
  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
  0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
};

static const uint8_t s_receiver_b[AUDIO_COMPANION_RECEIVER_ID_BYTES] = {
  0xff, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
  0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
};

PBL_TEST_SETUP(audio_companion_auth) {
  fake_spi_flash_init(0, 0x1000000);
  fake_pfs_mount();
  audio_companion_auth_init();
}

PBL_TEST_TEARDOWN(audio_companion_auth) {
}

PBL_TEST(audio_companion_auth, empty_slot_by_default) {
  pbl_test_assert(!audio_companion_auth_receiver_exists());
  pbl_test_assert_eq(audio_companion_auth_evaluate(s_receiver_a), AudioCompanionAuthEvalNoReceiver);
  char name[32];
  pbl_test_assert(!audio_companion_auth_get_receiver_name(name, sizeof(name)));
}

PBL_TEST(audio_companion_auth, bind_then_match) {
  pbl_test_assert(audio_companion_auth_store_receiver(s_receiver_a, "Audio Companion"));
  pbl_test_assert(audio_companion_auth_receiver_exists());
  pbl_test_assert_eq(audio_companion_auth_evaluate(s_receiver_a), AudioCompanionAuthEvalMatch);

  char name[32];
  pbl_test_assert(audio_companion_auth_get_receiver_name(name, sizeof(name)));
  pbl_test_assert_str_eq(name, "Audio Companion");
}

PBL_TEST(audio_companion_auth, mismatch_fails_closed) {
  pbl_test_assert(audio_companion_auth_store_receiver(s_receiver_a, "Audio Companion"));
  pbl_test_assert_eq(audio_companion_auth_evaluate(s_receiver_b), AudioCompanionAuthEvalMismatch);

  // A second bind without revoke must be refused even for the same identity.
  pbl_test_assert(!audio_companion_auth_store_receiver(s_receiver_b, "Impostor"));
  pbl_test_assert(!audio_companion_auth_store_receiver(s_receiver_a, "Audio Companion"));
  pbl_test_assert_eq(audio_companion_auth_evaluate(s_receiver_a), AudioCompanionAuthEvalMatch);
}

PBL_TEST(audio_companion_auth, forget_allows_rebind) {
  pbl_test_assert(audio_companion_auth_store_receiver(s_receiver_a, "Audio Companion"));
  audio_companion_auth_forget_receiver();
  pbl_test_assert(!audio_companion_auth_receiver_exists());
  pbl_test_assert_eq(audio_companion_auth_evaluate(s_receiver_a), AudioCompanionAuthEvalNoReceiver);

  pbl_test_assert(audio_companion_auth_store_receiver(s_receiver_b, "Replacement"));
  pbl_test_assert_eq(audio_companion_auth_evaluate(s_receiver_b), AudioCompanionAuthEvalMatch);
  pbl_test_assert_eq(audio_companion_auth_evaluate(s_receiver_a), AudioCompanionAuthEvalMismatch);
}

PBL_TEST(audio_companion_auth, marks_persist_and_are_wiped_when_the_receiver_changes) {
  pbl_test_assert(audio_companion_auth_store_receiver(s_receiver_a, "Audio Companion"));
  const uint8_t marks[] = {1, 2, 3, 4};
  uint8_t restored[sizeof(marks)] = {0};
  pbl_test_assert(audio_companion_auth_save_marks(marks, sizeof(marks)));
  audio_companion_auth_init();
  pbl_test_assert(audio_companion_auth_load_marks(restored, sizeof(restored)));
  pbl_test_assert_mem_eq(marks, restored, sizeof(marks));
  audio_companion_auth_forget_receiver();
  pbl_test_assert(audio_companion_auth_store_receiver(s_receiver_b, "New phone"));
  pbl_test_assert(!audio_companion_auth_load_marks(restored, sizeof(restored)));
}

PBL_TEST(audio_companion_auth, persists_across_reinit) {
  pbl_test_assert(audio_companion_auth_store_receiver(s_receiver_a, "Audio Companion"));

  // Simulate reboot: re-init reloads from the settings file (flash persists).
  audio_companion_auth_init();
  pbl_test_assert(audio_companion_auth_receiver_exists());
  pbl_test_assert_eq(audio_companion_auth_evaluate(s_receiver_a), AudioCompanionAuthEvalMatch);
  char name[32];
  pbl_test_assert(audio_companion_auth_get_receiver_name(name, sizeof(name)));
  pbl_test_assert_str_eq(name, "Audio Companion");

  audio_companion_auth_forget_receiver();
  audio_companion_auth_init();
  pbl_test_assert(!audio_companion_auth_receiver_exists());
}

PBL_TEST(audio_companion_auth, max_length_name_is_terminated) {
  pbl_test_assert(audio_companion_auth_store_receiver(s_receiver_a, "xxxxxxxxxxxxxxxxxxxxxxxx"));
  char name[AUDIO_COMPANION_MAX_RECEIVER_NAME_BYTES + 1];
  pbl_test_assert(audio_companion_auth_get_receiver_name(name, sizeof(name)));
  pbl_test_assert_eq(strlen(name), AUDIO_COMPANION_MAX_RECEIVER_NAME_BYTES);
}
