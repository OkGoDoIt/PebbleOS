/* SPDX-License-Identifier: Apache-2.0 */

#include <inttypes.h>
#include <string.h>

#include <pbl/logging/logging.h>
#include <pbl/settings/settings.h>

#include <pebble/services/audio_companion/memory_trial.h>

PBL_LOG_MODULE_DEFINE(service_audio_companion, CONFIG_SERVICE_AUDIO_COMPANION_LOG_LEVEL);

//! A file of its own: the service's main settings file is sized for what it already holds, and a
//! trial switch that cannot be written would leave the trial unable to stop itself. Written when
//! the switch changes and once on the first boot, so wear is nothing.
#define MEMORY_TRIAL_SETTINGS_FILE_NAME "/audiocomptrial"
#define MEMORY_TRIAL_SETTINGS_FILE_SIZE (256)
#define MEMORY_TRIAL_KEY                "switch"

bool audio_companion_memory_trial_storage_load(AudioCompanionMemoryTrialRecord *record_out) {
  struct pbl_settings_file file;
  if (pbl_settings_open(&file, MEMORY_TRIAL_SETTINGS_FILE_NAME, MEMORY_TRIAL_SETTINGS_FILE_SIZE) !=
      0) {
    return false;
  }
  const int status = pbl_settings_get(&file, MEMORY_TRIAL_KEY, strlen(MEMORY_TRIAL_KEY), record_out,
                                      sizeof(*record_out));
  pbl_settings_close(&file);
  return status == 0;
}

bool audio_companion_memory_trial_storage_save(const AudioCompanionMemoryTrialRecord *record) {
  struct pbl_settings_file file;
  if (pbl_settings_open(&file, MEMORY_TRIAL_SETTINGS_FILE_NAME, MEMORY_TRIAL_SETTINGS_FILE_SIZE) !=
      0) {
    PBL_LOG_ERR("Audio companion memory trial: could not open its settings file");
    return false;
  }
  const int status =
      pbl_settings_set(&file, MEMORY_TRIAL_KEY, strlen(MEMORY_TRIAL_KEY), record, sizeof(*record));
  pbl_settings_close(&file);
  if (status != 0) {
    PBL_LOG_ERR("Audio companion memory trial: could not save its switch: %" PRId32,
                (int32_t)status);
    return false;
  }
  return true;
}
