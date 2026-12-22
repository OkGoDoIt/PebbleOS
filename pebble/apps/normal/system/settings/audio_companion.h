/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <pebble/apps/system/settings/menu.h>

#ifdef CONFIG_SERVICE_AUDIO_COMPANION
const SettingsModuleMetadata *settings_audio_companion_get_info(void);
#endif
