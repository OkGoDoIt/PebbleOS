/* SPDX-License-Identifier: Apache-2.0 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <pbl/drivers/bt_hci/sf32lb.h>
#include <pbl/kernel/idle.h>
#include <pbl/kernel/time.h>
#include <pbl/logging/logging.h>
#include <pbl/soc/sifli/idle.h>

#include <pbl_test.h>
#include <pebble/services/mic_manager.h>
#include <services/audio_companion/power.h>

static uint64_t s_now;
static uint32_t s_samples;
static char s_lines[6][160];
static size_t s_count;

uint64_t pbl_uptime_ms(void) {
  return s_now;
}

uint32_t pbl_cycles_per_sec(void) {
  return 240000000U;
}

uint64_t pbl_idle_residency_us(pbl_idle_state_id_t state) {
  return state == SOC_SF32LB_IDLE_DEEPWFI ? s_now * 500U : 0;
}

void soc_sf32lb_get_idle_stats(struct soc_sf32lb_idle_stats *out) {
  *out = (struct soc_sf32lb_idle_stats){.audio_ms = s_now, .attempts = s_now / 40U};
}

const struct pbl_bt_hci *const BT_HCI = nullptr;
uint32_t pbl_bt_hci_sf32lb_busy_ms(const struct pbl_bt_hci *hci) {
  return s_now / 100U;
}

void mic_source_get_drop_stats(struct mic_source_drop_stats *stats) {
  *stats = (struct mic_source_drop_stats){.dropped_ms = s_samples * 20U};
}

void mic_source_take_work(struct mic_source_work *work) {
  *work = (struct mic_source_work){.periods = 7500, .period_cycles = 24000000U};
}

void audio_companion_take_work(struct audio_companion_work *out) {
  *out = (struct audio_companion_work){.primary = 24000000000ULL, .mode = 2};
  ++s_samples;
}

void pbl_log(uint8_t level, const char *file, int line, const char *fmt, ...) {
  va_list args;
  pbl_test_assert(s_count < 6);
  va_start(args, fmt);
  vsnprintf(s_lines[s_count++], sizeof(s_lines[0]), fmt, args);
  va_end(args);
}

PBL_TEST(audio_companion_power, no_partial_resets_and_sleep_and_loss_use_deltas) {
  s_now = 299999;
  audio_companion_power_poll(nullptr);
  pbl_test_assert_eq(s_samples, 0);
  for (int i = 1; i <= 2; ++i) {
    s_count = 0;
    s_now = 300000U * i;
    audio_companion_power_poll(nullptr);
    audio_companion_power_poll(nullptr);
    pbl_test_assert_eq(s_samples, i);
    pbl_test_assert_eq(s_count, 6);
    pbl_test_assert(strstr(s_lines[0], " 300000 300000 0 150000 0 2"));
    pbl_test_assert(strstr(s_lines[1], " 0 100000 0 0 0 0"));
    pbl_test_assert(strstr(s_lines[4], " 7500 100 0 20 0 0"));
    pbl_test_assert(strstr(s_lines[5], " 7500 0 3000 240000 0 0"));
  }
}
