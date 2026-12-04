/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

//! @file services.c
//!
//! This file should control the initialization of the various services in the right order.
//! I'll slowly move initialization routines into here as we continue to refactor services.
//! For now this will just be woefully incomplete.

#include <pbl/bluetooth/prf_store.h>
#include <pbl/cron/cron.h>
#include <pbl/util/size.h>

#include <kernel/remote_input.h>
#include <mfg/mfg_info.h>
#include <pebble/services/accel_manager.h>
#include <pebble/services/app_session.h>
#ifdef CONFIG_SERVICE_AUDIO_COMPANION
#include <pebble/services/audio_companion.h>
#endif
#include <pebble/services/bluetooth/bonding.h>
#include <pebble/services/firmware_update.h>
#include <pebble/services/hrm/hrm_manager.h>
#include <pebble/services/light.h>
#include <pebble/services/poll_remote.h>
#include <pebble/services/put_bytes/put_bytes.h>
#include <pebble/services/runlevel_impl.h>
#include <pebble/services/services_common.h>
#include <pebble/services/touch/touch.h>
#include <pebble/services/vibe_pattern.h>

void services_common_init(void) {
  firmware_update_init();
  put_bytes_init();
  poll_remote_init();
  accel_manager_init();
  light_init();

  pbl_cron_init();

  pbl_bt_prf_store_init();
  bt_bonding_init();

#if !defined(CONFIG_RECOVERY_FW)
  app_session_capabilities_init();
#endif

  remote_input_init();

  bt_ctl_init();

#ifdef CONFIG_SERVICE_TOUCH
  // Gate on the same symbol that compiles touch.c and its consumers (e.g. the remote input
  // endpoint), so no configuration can reach the touch service before touch_init() has run.
  touch_init();
#endif

#ifdef CONFIG_HRM
  hrm_manager_init();
#endif
}

static struct ServiceRunLevelSetting s_runlevel_settings[] = {
  {
    .set_enable_fn = accel_manager_enable,
    .enable_mask = R_Stationary | R_FirmwareUpdate | R_Normal,
  },
  {
    .set_enable_fn = light_allow,
    .enable_mask = R_LowPower | R_FirmwareUpdate | R_Normal,
  },
  {.set_enable_fn = vibe_service_set_enabled,
   .enable_mask = R_LowPower | R_FirmwareUpdate | R_Normal},
  {
    .set_enable_fn = bt_ctl_set_enabled,
    .enable_mask = R_FirmwareUpdate | R_Normal,
#ifdef CONFIG_SERVICE_AUDIO_COMPANION
    // Stationary would drop the link the audio companion streams over; it mutes the microphone
    // itself while still and quiet instead.
    .keep_enabled_fn = audio_companion_keeps_bluetooth_enabled,
#endif
  },
#ifdef CONFIG_HRM
  {
    .set_enable_fn = hrm_manager_enable,
    .enable_mask = R_Normal,
  },
#endif
};

void services_common_set_runlevel(RunLevel runlevel) {
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_runlevel_settings); ++i) {
    struct ServiceRunLevelSetting *service = &s_runlevel_settings[i];
    service->set_enable_fn(runlevel_setting_enabled(service, runlevel));
  }
}
