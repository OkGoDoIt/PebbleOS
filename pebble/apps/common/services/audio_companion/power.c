/* SPDX-License-Identifier: Apache-2.0 */

#include "power.h"

#include <inttypes.h>

#include <pbl/drivers/bt_hci/sf32lb.h>
#include <pbl/kernel/idle.h>
#include <pbl/kernel/time.h>
#include <pbl/logging/logging.h>
#include <pbl/soc/sifli/idle.h>

#include <pebble/services/mic_manager.h>

PBL_LOG_MODULE_DECLARE(service_audio_companion, CONFIG_SERVICE_AUDIO_COMPANION_LOG_LEVEL);

// SysWorkq serializes the presence and battery callbacks. No additional timer. Use actual
// elapsed time because the battery callbacks can be sparse before the receiver first connects.
#define MIN_WINDOW_MS (5U * 60U * 1000U)

struct snapshot {
  uint32_t end;
  uint32_t wfi;
  uint32_t deep_wfi;
  uint32_t deep_sleep;
  uint32_t bt_busy;
  struct soc_sf32lb_idle_stats clocks;
  struct mic_source_drop_stats loss;
};

static struct snapshot s_last;

static uint32_t prv_ms(uint64_t cycles, uint32_t khz) {
  return (uint32_t)(cycles / khz);
}

void audio_companion_power_poll(void *data) {
  const uint32_t end = (uint32_t)pbl_uptime_ms();
  const uint32_t elapsed = end - s_last.end;
  if (elapsed < MIN_WINDOW_MS) {
    return;
  }
  const uint32_t khz = pbl_cycles_per_sec() / 1000U;
  if (!khz) {
    return;
  }

  struct audio_companion_work w;
  struct mic_source_work mic;
  audio_companion_take_work(&w);
  mic_source_take_work(&mic);
  struct snapshot now = {
    .end = end,
    .wfi = pbl_idle_residency_us(SOC_SF32LB_IDLE_WFI) / 1000U,
    .deep_wfi = pbl_idle_residency_us(SOC_SF32LB_IDLE_DEEPWFI) / 1000U,
    .deep_sleep = pbl_idle_residency_us(SOC_SF32LB_IDLE_DEEPSLEEP) / 1000U,
    .bt_busy = pbl_bt_hci_sf32lb_busy_ms(BT_HCI),
  };
  soc_sf32lb_get_idle_stats(&now.clocks);
  mic_source_get_drop_stats(&now.loss);

  // AP1 is local to the bug report. Key all six lines by end uptime so a partial window is
  // detectable. Times in ms, except the worst individual encode in cycles. A timed stage can
  // include preemption. The controller's idle block overlaps CPU work and is not radio airtime.
  PBL_LOG_ALWAYS("AP1 window %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32
                 " %" PRIu32,
                 end, elapsed, now.clocks.audio_ms - s_last.clocks.audio_ms, now.wfi - s_last.wfi,
                 now.deep_wfi - s_last.deep_wfi, now.deep_sleep - s_last.deep_sleep, w.mode);
  PBL_LOG_ALWAYS("AP1 work %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32
                 " %" PRIu32,
                 end, prv_ms(w.prepare, khz), prv_ms(w.primary, khz), prv_ms(w.secondary, khz),
                 prv_ms(w.store, khz), prv_ms(w.pack, khz), prv_ms(w.submit, khz));
  PBL_LOG_ALWAYS("AP1 frames %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32
                 " %" PRIu32,
                 end, w.input, w.quiet, w.first_calls, w.second_calls, w.held, w.stored);
  PBL_LOG_ALWAYS("AP1 data %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32
                 " %" PRIu32,
                 end, w.batches, w.frames, w.bytes, w.refused, w.replayed, w.pending);
  PBL_LOG_ALWAYS("AP1 mic %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32
                 " %" PRIu32,
                 end, mic.periods, prv_ms(mic.period_cycles, khz), prv_ms(mic.copy_cycles, khz),
                 now.loss.dropped_ms - s_last.loss.dropped_ms,
                 now.loss.second_dropped_ms - s_last.loss.second_dropped_ms,
                 now.loss.xruns - s_last.loss.xruns);
  PBL_LOG_ALWAYS("AP1 idle %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32
                 " %" PRIu32,
                 end, now.clocks.attempts - s_last.clocks.attempts,
                 now.clocks.fallbacks - s_last.clocks.fallbacks, now.bt_busy - s_last.bt_busy, khz,
                 w.max_encode_cycles, w.external);
  s_last = now;
}
