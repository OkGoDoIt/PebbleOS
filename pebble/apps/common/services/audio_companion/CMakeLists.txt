# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

set(sources
  audio_companion.c
  auth.c
  presence.c
  presence_platform.c
  protocol.c
  reboot_trace.c
  reboot_trace_storage.c
  spool.c
)
if(CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS)
  list(APPEND sources power.c)
endif()
if(CONFIG_SERVICE_AUDIO_COMPANION_MUSE)
  list(APPEND sources muse_setup_relay.c)
endif()
if(CONFIG_SERVICE_AUDIO_COMPANION_PTT)
  list(APPEND sources assistant_view.c watch_actions.c watch_actions_platform.c watch_actions_alarms.c watch_actions_timers.c)
endif()
if(CONFIG_SERVICE_AUDIO_COMPANION_MEMORY_TRIAL)
  list(APPEND sources memory_trial.c memory_trial_storage.c)
endif()
if(CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST)
  list(APPEND sources dual_mic_test.c)
endif()
pbl_library()
pbl_library_sources(${sources})
