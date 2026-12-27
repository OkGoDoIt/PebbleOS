/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "mic_source.h"

#include <pbl/kernel/mutex.h>
#include <pbl/logging/logging.h>

#include <pebble/core/event_loop.h>
#include <pebble/popups/mic_banner.h>
#include <pebble/process_management/app_manager.h>
#include <pebble/services/mic_manager.h>
#include <pebble/ui/modals/modal_manager.h>

PBL_LOG_MODULE_DEFINE(service_mic_manager, CONFIG_SERVICE_MIC_MANAGER_LOG_LEVEL);

static PBL_MUTEX_DEFINE(s_lock);

typedef struct {
  MicClient owner;
  //! App client holding the mic for a start that is still pending
  MicClient reserved;
  MicManagerPreemptedCb on_preempted;
  void *preempt_context;
  //! Set while dictation is taking the mic away from an app, so the app cannot slip back in
  //! between the preempt callback and the restart.
  bool preempting;
  bool dictation_active;
  bool banner_dirty;  //!< Owner changed to or from an app since the last post
  bool banner_queued; //!< A banner sync is waiting on Main
  //! The background client holds the mic for a user action, so apps cannot take it
  bool background_held;
  //! The background client was refused or preempted, and is told once the mic is free
  bool background_waiting;
  MicManagerFreeCb background_free_cb;
  void *background_free_context;
} MicManagerState;

static MicManagerState s_state;

void mic_manager_init(void) {
  s_state = (MicManagerState){};
}

static bool prv_is_app(MicClient client) {
  return (client != MicClientNone) && (client != MicClientVoiceDictation) &&
         (client != MicClientBackground);
}

//! Whether an app may take the mic from its owner
static bool prv_owner_yields_to_apps_locked(void) {
  return (s_state.owner == MicClientBackground) && !s_state.background_held;
}

// The banner is UI, so it follows the owner from Main whichever task changed it.
static void prv_sync_banner(void *unused) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_state.banner_queued = false;
  const bool show = prv_is_app(s_state.owner);
  pbl_mutex_unlock(&s_lock);
  if (show) {
    mic_banner_show();
  } else {
    mic_banner_hide();
  }
}

static void prv_set_owner_locked(MicClient client) {
  if (prv_is_app(s_state.owner) || prv_is_app(client)) {
    s_state.banner_dirty = true;
  }
  s_state.owner = client;
}

//! Posts the banner sync only once unlocked: main_work_call() can block while Main waits on us.
//! The background client hears that the mic is free the same way.
static void prv_unlock(void) {
  const bool post = s_state.banner_dirty && !s_state.banner_queued;
  s_state.banner_dirty = false;
  s_state.banner_queued |= post;
  MicManagerFreeCb free_cb = nullptr;
  void *free_context = nullptr;
  if (s_state.background_waiting && (s_state.owner == MicClientNone) &&
      (s_state.reserved == MicClientNone) && !s_state.preempting && !s_state.dictation_active) {
    s_state.background_waiting = false;
    free_cb = s_state.background_free_cb;
    free_context = s_state.background_free_context;
  }
  pbl_mutex_unlock(&s_lock);
  if (post) {
    main_work_call(prv_sync_banner, nullptr);
  }
  if (free_cb) {
    free_cb(free_context);
  }
}

static void prv_note_refused_locked(MicClient client) {
  if (client == MicClientBackground) {
    s_state.background_waiting = true;
  }
}

//! Stops the owner's mic and returns its preempted callback, to be called once unlocked.
static MicManagerPreemptedCb prv_take_mic_locked(void **preempt_context) {
  const MicManagerPreemptedCb preempted_cb = s_state.on_preempted;
  *preempt_context = s_state.preempt_context;
  if (s_state.owner == MicClientBackground) {
    s_state.background_waiting = true;
  }
  mic_source_stop();
  prv_set_owner_locked(MicClientNone);
  s_state.on_preempted = nullptr;
  s_state.preempt_context = nullptr;
  return preempted_cb;
}

static bool prv_start_source(uint8_t channels, MicDataHandlerCB handler, void *context,
                             int16_t *buffer, size_t buffer_len) {
  if (channels != MIC_MANAGER_CHANNELS) {
#if defined(CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC) || \
    defined(CONFIG_SERVICE_AUDIO_COMPANION_DUAL_MIC_TEST)
    return mic_source_start_channels(handler, context, buffer, buffer_len, channels);
#else
    return false;
#endif
  }
  return mic_source_start(handler, context, buffer, buffer_len);
}

static bool prv_start_locked(MicClient client, uint8_t channels, MicDataHandlerCB handler,
                             void *context, int16_t *buffer, size_t buffer_len,
                             MicManagerPreemptedCb on_preempted, void *preempt_context) {
  if (!prv_start_source(channels, handler, context, buffer, buffer_len)) {
    PBL_LOG_WRN("Mic failed to start for client %u", client);
    return false;
  }
  prv_set_owner_locked(client);
  if (s_state.reserved == client) {
    s_state.reserved = MicClientNone;
  }
  s_state.on_preempted = on_preempted;
  s_state.preempt_context = preempt_context;
  PBL_LOG_DBG("Mic acquired by client %u", client);
  return true;
}

bool mic_manager_acquire(MicClient client, MicDataHandlerCB handler, void *context, int16_t *buffer,
                         size_t buffer_len, MicManagerPreemptedCb on_preempted,
                         void *preempt_context) {
  return mic_manager_acquire_channels(client, MIC_MANAGER_CHANNELS, handler, context, buffer,
                                      buffer_len, on_preempted, preempt_context);
}

bool mic_manager_acquire_channels(MicClient client, uint8_t channels, MicDataHandlerCB handler,
                                  void *context, int16_t *buffer, size_t buffer_len,
                                  MicManagerPreemptedCb on_preempted, void *preempt_context) {
  if ((client == MicClientNone) || !handler || !buffer || (buffer_len == 0)) {
    return false;
  }

  pbl_mutex_lock(&s_lock, PBL_FOREVER);

  if (s_state.preempting || (s_state.owner == client)) {
    if (s_state.owner != client) {
      prv_note_refused_locked(client);
    }
    prv_unlock();
    return false;
  }

  const bool held_for_other =
      ((s_state.reserved != MicClientNone) && (s_state.reserved != client)) ||
      s_state.dictation_active;
  if ((s_state.owner == MicClientNone) &&
      (!held_for_other || (client == MicClientVoiceDictation))) {
    const bool rv = prv_start_locked(client, channels, handler, context, buffer, buffer_len,
                                     on_preempted, preempt_context);
    prv_unlock();
    return rv;
  }

  // Dictation preempts anyone; apps preempt only a background owner that isn't held
  const bool may_preempt =
      (s_state.owner != MicClientNone) &&
      ((client == MicClientVoiceDictation) ||
       ((client != MicClientBackground) && !held_for_other && prv_owner_yields_to_apps_locked()));
  if (!may_preempt) {
    PBL_LOG_DBG("Mic busy (owner %u, reserved %u), refusing client %u", s_state.owner,
                s_state.reserved, client);
    prv_note_refused_locked(client);
    prv_unlock();
    return false;
  }

  PBL_LOG_DBG("Client %u preempting mic owner %u", client, s_state.owner);
  void *preempted_ctx;
  const MicManagerPreemptedCb preempted_cb = prv_take_mic_locked(&preempted_ctx);
  s_state.preempting = true;
  prv_unlock();

  if (preempted_cb) {
    preempted_cb(preempted_ctx);
  }

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_state.preempting = false;
  const bool rv = prv_start_locked(client, channels, handler, context, buffer, buffer_len,
                                   on_preempted, preempt_context);
  prv_unlock();
  return rv;
}

bool mic_manager_reserve(MicClient client) {
  if (!prv_is_app(client)) {
    return false;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool owner_free = (s_state.owner == MicClientNone) || prv_owner_yields_to_apps_locked();
  const bool rv = !s_state.preempting && !s_state.dictation_active && owner_free &&
                  (s_state.reserved == MicClientNone);
  if (rv) {
    s_state.reserved = client;
  }
  prv_unlock();
  return rv;
}

void mic_manager_release(MicClient client) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (client == MicClientBackground) {
    // It no longer wants the mic, so it need not hear when the mic is free
    s_state.background_waiting = false;
  }
  if ((client != MicClientNone) && (s_state.reserved == client)) {
    s_state.reserved = MicClientNone;
  }
  if ((client != MicClientNone) && (s_state.owner == client)) {
    mic_source_stop();
    prv_set_owner_locked(MicClientNone);
    s_state.on_preempted = nullptr;
    s_state.preempt_context = nullptr;
    PBL_LOG_DBG("Mic released by client %u", client);
  }
  prv_unlock();
}

void mic_manager_set_dictation_active(bool active) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_state.dictation_active = active;
  MicManagerPreemptedCb preempted_cb = nullptr;
  void *preempted_ctx = nullptr;
  if (active && (s_state.owner == MicClientBackground)) {
    // The session needs the mic and the shared encoder from its start
    PBL_LOG_DBG("Dictation stopping the background mic");
    preempted_cb = prv_take_mic_locked(&preempted_ctx);
  }
  prv_unlock();
  if (preempted_cb) {
    preempted_cb(preempted_ctx);
  }
}

MicClient mic_manager_get_owner(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const MicClient owner = s_state.owner;
  prv_unlock();
  return owner;
}

bool mic_manager_is_busy(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool owner_busy = (s_state.owner != MicClientNone) && !prv_owner_yields_to_apps_locked();
  const bool busy = owner_busy || (s_state.reserved != MicClientNone) || s_state.dictation_active;
  prv_unlock();
  return busy;
}

void mic_manager_set_background_free_cb(MicManagerFreeCb cb, void *context) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_state.background_free_cb = cb;
  s_state.background_free_context = context;
  prv_unlock();
}

void mic_manager_set_background_held(bool held) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_state.background_held = held;
  prv_unlock();
}

MicManagerAppCheck mic_manager_check_app(PebbleTask task) {
  if (task != PebbleTask_App) {
    return MicManagerAppNotForeground;
  }
  if (app_manager_is_watchface_running()) {
    return MicManagerAppWatchface;
  }
  if (modal_manager_get_enabled() && !(modal_manager_get_properties() & ModalProperty_Unfocused)) {
    return MicManagerAppNotForeground;
  }
  if (!app_manager_get_current_app_md()) {
    return MicManagerAppNotForeground;
  }
  return MicManagerAppOk;
}
