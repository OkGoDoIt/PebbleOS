/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <pbl/drivers/bt_hci/driver.h>
#include <pbl/drivers/mbox.h>
#include <pbl/drivers/remoteproc.h>
#include <pbl/kernel/timer.h>
#include <pbl/kernel/work.h>

/**
 * @defgroup drivers_bt_hci_sf32lb SiFli SF32LB LCPU
 * @ingroup drivers_bt_hci
 * @brief The controller the SF32LB ROM runs on the LCPU, reached over shared memory.
 *
 * H4 packets go through a byte ring each way, rung for with mailbox doorbells. On the SF32LB52
 * the controller keeps the audio of a synchronous connection off HCI, in a pair of rings of its
 * own, which the driver turns into H4 synchronous data and back. The identity address in the
 * eFUSE, where there is one, is given to the controller as it boots.
 *
 * The LCPU can miss a doorbell. It then leaves what was sent unread, and as a doorbell in flight
 * holds back the next ones, nothing is sent until the host gives up on the controller. The driver
 * watches for that while the LCPU has something to take, wakes it and rings again.
 * @{
 */

/** @brief Times the LCPU stopped taking what the host sends, since boot. */
struct pbl_bt_hci_sf32lb_stalls {
  /** Stalls: neither a read nor an answered doorbell for a while. */
  uint32_t stalls;
  /** Of those, the ones where the LCPU had taken a doorbell, without reading. */
  uint32_t taken;
  /** Of those, the ones with nothing left to read, only the doorbell to take. */
  uint32_t empty;
  /** Stalls that ended with the LCPU taking it all or reading on. */
  uint32_t recovered;
  /** Doorbells rung again. */
  uint32_t rings;
};

/** @cond INTERNAL_HIDDEN */
#define PBL_BT_HCI_SF32LB_PKT_MAX (1U + 3U + 255U)

struct pbl_bt_hci_sf32lb;

struct pbl_bt_hci_sf32lb_sco {
  uint16_t handle;
  uint16_t frame_len;
  uint8_t air_mode;
  bool active;
  unsigned int bad_frames;
  unsigned int tx_dropped;
};

struct pbl_bt_hci_sf32lb_state {
  const struct pbl_bt_hci_sf32lb *sf;
  struct pbl_mbox_client cl;
  struct pbl_mbox_client audio_cl;
  struct pbl_bt_hci_sf32lb_sco sco;
  uint8_t pkt[PBL_BT_HCI_SF32LB_PKT_MAX];
  uint16_t pkt_len;
  uint16_t pkt_need;
  uint16_t pkt_out;
  uint16_t pass;
  bool pkt_done;
  volatile uint32_t rx_pending;
  bool busy;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  uint32_t busy_start_ms;
  uint32_t busy_total_ms;
#endif
  uint8_t tx_type;
  uint16_t tx_left;
  uint8_t sco_tx[3U + 255U];
  uint16_t sco_tx_len;
  bool idle;
  struct pbl_timer stall_timer;
  struct pbl_work stall_work;
  struct pbl_delayed_work stall_report;
  void (*stall_cb)(void);
  struct pbl_bt_hci_sf32lb_stalls stalls;
  uint64_t stall_reported_ms;
  uint32_t stall_rd;
  uint8_t stall_rings;
  bool stall_watch;
  bool stall_read;
  bool stall_taken;
  bool stalled;
  bool stall_long;
  bool stall_awake;
  bool stall_first;
  bool stall_reported;
};
/** @endcond */

/** @brief SF32LB LCPU controller. */
struct pbl_bt_hci_sf32lb {
  /** Controller. */
  struct pbl_bt_hci hci;
  /** Driver runtime state. */
  struct pbl_bt_hci_sf32lb_state *state;
  /** LCPU. */
  const struct pbl_rproc *lcpu;
};

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
/** @brief Total ms the controller mailbox has blocked idle, including an open wait. */
uint32_t pbl_bt_hci_sf32lb_busy_ms(const struct pbl_bt_hci *hci);
#endif

/**
 * @brief Get the count of stalls of the LCPU since boot, closed and open.
 *
 * @param hci Controller, of this driver.
 * @param[out] stalls Counts.
 */
void pbl_bt_hci_sf32lb_get_stalls(const struct pbl_bt_hci *hci,
                                  struct pbl_bt_hci_sf32lb_stalls *stalls);

/**
 * @brief Set a function to call when the counts changed, e.g. to store them.
 *
 * It runs on @ref pbl_sys_workq, once a stall ends and at most once a minute. A stall that lasts,
 * and may end in a reboot, is told of before it ends, at most once a second.
 *
 * @param hci Controller, of this driver.
 * @param cb Function, or @c nullptr for none.
 */
void pbl_bt_hci_sf32lb_set_stall_cb(const struct pbl_bt_hci *hci, void (*cb)(void));

/** @cond INTERNAL_HIDDEN */
extern const struct pbl_bt_hci_ops pbl_bt_hci_sf32lb_ops;
int pbl_bt_hci_sf32lb_init(const struct pbl_device *dev);
/** @endcond */

/**
 * @brief Define an SF32LB LCPU controller.
 *
 * @param sym Symbol.
 * @param _name Name.
 * @param _lcpu LCPU, run by the SF32LB remote processor driver.
 */
#define PBL_BT_HCI_SF32LB_DEFINE(sym, _name, _lcpu)                              \
  PBL_BT_HCI_STATE_DEFINE(sym);                                                  \
  static struct pbl_bt_hci_sf32lb_state sym##_sf32lb_state;                      \
  PBL_DEVICE_INSTANCE(sym, struct pbl_bt_hci_sf32lb, struct pbl_bt_hci, hci) = { \
    .hci = PBL_BT_HCI_INIT(sym, _name, pbl_bt_hci_sf32lb_init, &(_lcpu)->dev,    \
                           &pbl_bt_hci_sf32lb_ops),                              \
    .state = &sym##_sf32lb_state,                                                \
    .lcpu = (_lcpu),                                                             \
  }

/** @} */
