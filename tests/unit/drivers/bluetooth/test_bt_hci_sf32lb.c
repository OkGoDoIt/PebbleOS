/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <pbl/drivers/bt_hci/sf32lb.h>
#include <pbl/drivers/remoteproc/sf32lb.h>
#include <pbl/kernel/idle.h>
#include <pbl/util/bits.h>

#include <pbl_test.h>

/* Where the LCPU ROM of the SF32LB52 keeps things, in its SRAM region */
#define RX_RING   0x2800U
#define RX_POOL   (RX_RING + 20U)
#define RX_SIZE   488U
#define NVDS      0xfe00U
#define AUDIO     0xe000U
#define DOWNLINK  (AUDIO + 0x00U)
#define UPLINK    (AUDIO + 0x20U)
#define DOWN_POOL (AUDIO + 0x50U)
#define POOL_SIZE 460U
#define UP_POOL   (DOWN_POOL + POOL_SIZE)
#define SRAM_SIZE 0x10100U
#define IPC_SIZE  532U
#define TX_SIZE   512U

#define IDX_MASK PBL_GENMASK(31, 16)

#define HANDLE          0x0042U
#define AIR_CVSD        0x02U
#define AIR_TRANSPARENT 0x03U

struct ring {
  uint32_t rd_buf;
  uint32_t wr_buf;
  uint32_t rd_idx;
  uint32_t wr_idx;
  int16_t size;
};

/* Aligned as the words the rings are made of */
static union {
  uint32_t words[SRAM_SIZE / 4U];
  uint8_t bytes[SRAM_SIZE];
} s_sram;
static union {
  uint32_t words[IPC_SIZE / 4U];
  uint8_t bytes[IPC_SIZE];
} s_ipc;
static struct pbl_mem_region s_sram_region;
static struct pbl_mem_region s_ipc_region;

static int s_sram_users;
static int s_starts;
static int s_stops;
static int s_doorbells;
static int s_idle_blocks;
static uint64_t s_now_ms;

/* The doorbell of the host, as the mailbox keeps it: one in flight, and maybe one behind it */
static bool s_in_flight;
static bool s_queued;
static int s_resends;
static int s_irq_locks;

/* The timer and the works of the driver, run by hand */
static struct pbl_timer *s_timer;
static uint64_t s_timer_due_ms;
static struct pbl_work *s_stall_work;
static struct pbl_delayed_work *s_report;
static uint64_t s_report_due_ms;
static int s_reports;
static int s_sram_gets;
/* What the LCPU does as it is woken */
static void (*s_on_wake)(void);

static const struct pbl_mbox_client *s_clients[4];
static const struct pbl_mbox_chan s_chans[4];
enum {
  CHAN_TX,
  CHAN_RX,
  CHAN_AUDIO_TX,
  CHAN_AUDIO_RX
};

/* What the host takes */
static uint8_t s_rx[2048];
static size_t s_rx_len;
static size_t s_rx_room;

/* The remote processor */

static int prv_start(const struct pbl_rproc *rproc) {
  s_starts++;
  return 0;
}

static void prv_stop(const struct pbl_rproc *rproc) {
  s_starts--;
  s_stops++;
}

const struct pbl_rproc_ops pbl_rproc_sf32lb_ops = {
  .start = prv_start,
  .stop = prv_stop,
};

PBL_RPROC_STATE_DEFINE(s_lcpu);
static const struct pbl_rproc s_lcpu =
    PBL_RPROC_INIT(s_lcpu, "lcpu", nullptr, nullptr, &pbl_rproc_sf32lb_ops);

PBL_BT_HCI_SF32LB_DEFINE(s_bt, "bt", &s_lcpu);
#define BT (&s_bt_inst.hci)

uintptr_t pbl_rproc_sf32lb_da(const struct pbl_rproc *rproc, uintptr_t pa) {
  return pa;
}

const struct pbl_mem_region *pbl_rproc_sf32lb_get_ipc_mem(const struct pbl_rproc *rproc) {
  return &s_ipc_region;
}

const struct pbl_mem_region *pbl_rproc_sf32lb_get_sram(const struct pbl_rproc *rproc) {
  return &s_sram_region;
}

void pbl_rproc_sf32lb_sram_get(const struct pbl_rproc *rproc) {
  s_sram_users++;
  s_sram_gets++;
  if (s_on_wake != nullptr) {
    void (*fn)(void) = s_on_wake;

    s_on_wake = nullptr;
    fn();
  }
}

void pbl_rproc_sf32lb_sram_put(const struct pbl_rproc *rproc) {
  pbl_test_assert(s_sram_users > 0);
  s_sram_users--;
}

const struct pbl_mbox_chan *pbl_rproc_sf32lb_get_tx_chan(const struct pbl_rproc *rproc) {
  return &s_chans[CHAN_TX];
}

const struct pbl_mbox_chan *pbl_rproc_sf32lb_get_rx_chan(const struct pbl_rproc *rproc) {
  return &s_chans[CHAN_RX];
}

const struct pbl_mbox_chan *pbl_rproc_sf32lb_get_audio_tx_chan(const struct pbl_rproc *rproc) {
  return &s_chans[CHAN_AUDIO_TX];
}

const struct pbl_mbox_chan *pbl_rproc_sf32lb_get_audio_rx_chan(const struct pbl_rproc *rproc) {
  return &s_chans[CHAN_AUDIO_RX];
}

int pbl_mbox_request(const struct pbl_mbox_chan *chan, const struct pbl_mbox_client *cl) {
  /* A receive channel clears its doorbell in LPSYS */
  pbl_test_assert(s_sram_users > 0);
  s_clients[chan - s_chans] = cl;
  return 0;
}

void pbl_mbox_free(const struct pbl_mbox_chan *chan) {
  s_clients[chan - s_chans] = nullptr;
  if (chan == &s_chans[CHAN_TX]) {
    s_in_flight = false;
    s_queued = false;
  }
}

int pbl_mbox_send(const struct pbl_mbox_chan *chan, const void *msg) {
  pbl_test_assert(chan == &s_chans[CHAN_TX]);
  s_doorbells++;
  s_queued = s_in_flight;
  s_in_flight = true;
  return 0;
}

bool pbl_mbox_is_busy(const struct pbl_mbox_chan *chan) {
  return s_in_flight;
}

int pbl_mbox_resend(const struct pbl_mbox_chan *chan) {
  pbl_test_assert(chan == &s_chans[CHAN_TX]);
  pbl_test_assert(s_clients[CHAN_TX] != nullptr);
  /* The LCPU is awake to hear it */
  pbl_test_assert(s_sram_users > 0);
  if (!s_in_flight) {
    return -ENOENT;
  }
  s_resends++;
  return 0;
}

void pbl_irq_lock(void) {
  s_irq_locks++;
}

void pbl_irq_unlock(void) {
  pbl_test_assert(s_irq_locks > 0);
  s_irq_locks--;
}

static uint64_t prv_ticks_to_ms(pbl_timeout_t delay) {
  return ((uint64_t)delay.ticks * 1000U + CONFIG_KERNEL_TICK_HZ - 1U) / CONFIG_KERNEL_TICK_HZ;
}

void pbl_timer_init(struct pbl_timer *timer, pbl_timer_fn_t fn) {
  *timer = (struct pbl_timer)PBL_TIMER_INITIALIZER(fn);
}

void pbl_timer_start(struct pbl_timer *timer, pbl_timeout_t delay) {
  s_timer = timer;
  s_timer_due_ms = s_now_ms + prv_ticks_to_ms(delay);
}

void pbl_timer_stop(struct pbl_timer *timer) {
  s_timer = nullptr;
}

bool pbl_timer_is_active(const struct pbl_timer *timer) {
  return s_timer == timer;
}

bool pbl_work_submit(struct pbl_workq *q, struct pbl_work *work) {
  pbl_test_assert(q == &pbl_sys_workq_high);
  s_stall_work = work;
  return true;
}

bool pbl_work_cancel(struct pbl_work *work) {
  s_stall_work = nullptr;
  return true;
}

bool pbl_delayed_work_reschedule(struct pbl_workq *q, struct pbl_delayed_work *dwork,
                                 pbl_timeout_t delay) {
  s_report = nullptr;
  return !pbl_delayed_work_schedule(q, dwork, delay);
}

bool pbl_delayed_work_schedule(struct pbl_workq *q, struct pbl_delayed_work *dwork,
                               pbl_timeout_t delay) {
  pbl_test_assert(q == &pbl_sys_workq);
  if (s_report != nullptr) {
    return false;
  }
  s_report = dwork;
  s_report_due_ms = s_now_ms + prv_ticks_to_ms(delay);
  return true;
}

void pbl_idle_state_block(pbl_idle_state_id_t state) {
  s_idle_blocks++;
}

void pbl_idle_state_release(pbl_idle_state_id_t state) {
  s_idle_blocks--;
}

uint64_t pbl_uptime_ms(void) {
  return s_now_ms;
}

void pbl_sleep_ms(uint32_t ms) {
  s_now_ms += ms;
}

static void prv_run_stall_work(void) {
  struct pbl_work *work = s_stall_work;

  pbl_test_assert(work != nullptr);
  s_stall_work = nullptr;
  pbl_test_assert_eq(s_irq_locks, 0);
  work->fn(work);
}

static void prv_timer_expire(void) {
  struct pbl_timer *timer = s_timer;

  pbl_test_assert(timer != nullptr);
  s_timer = nullptr;
  timer->fn(timer);
}

/* Time goes by, with the works run as they come */
static void prv_pass_ms(uint32_t ms) {
  for (uint64_t end = s_now_ms + ms; s_now_ms < end;) {
    s_now_ms++;
    if (s_timer != nullptr && s_now_ms >= s_timer_due_ms) {
      const int gets = s_sram_gets;

      prv_timer_expire();
      /* The interrupt waits for nothing */
      pbl_test_assert_eq(s_sram_gets, gets);
    }
    if (s_stall_work != nullptr) {
      prv_run_stall_work();
    }
    if (s_report != nullptr && s_now_ms >= s_report_due_ms) {
      struct pbl_delayed_work *dwork = s_report;

      s_report = nullptr;
      dwork->work.fn(&dwork->work);
    }
  }
}

static void prv_count_report(void) {
  s_reports++;
}

static void prv_assert_stalls(uint32_t stalls, uint32_t taken, uint32_t empty, uint32_t recovered,
                              uint32_t rings) {
  struct pbl_bt_hci_sf32lb_stalls got;

  pbl_bt_hci_sf32lb_get_stalls(BT, &got);
  pbl_test_assert_eq(got.stalls, stalls);
  pbl_test_assert_eq(got.taken, taken);
  pbl_test_assert_eq(got.empty, empty);
  pbl_test_assert_eq(got.recovered, recovered);
  pbl_test_assert_eq(got.rings, rings);
}

/* The host */

static size_t prv_rx_cb(const struct pbl_bt_hci *hci, const uint8_t *data, size_t len, void *arg) {
  size_t take = len < s_rx_room ? len : s_rx_room;

  pbl_test_assert(s_rx_len + take <= sizeof(s_rx));
  memcpy(&s_rx[s_rx_len], data, take);
  s_rx_len += take;
  s_rx_room -= take;

  return take;
}

static void prv_assert_rx(const uint8_t *data, size_t len) {
  pbl_test_assert_eq(s_rx_len, len);
  pbl_test_assert(memcmp(s_rx, data, len) == 0);
  s_rx_len = 0U;
}

/* The controller */

static struct ring *prv_ring(uint32_t offset) {
  return (struct ring *)&s_sram.bytes[offset];
}

static uint32_t prv_advance(uint32_t ptr, uint32_t len, uint32_t size) {
  uint32_t idx = PBL_FIELD_GET(IDX_MASK, ptr) + len;
  uint32_t mirror = ptr & 0xffffU;

  if (idx >= size) {
    idx -= size;
    mirror ^= 0xffffU;
  }

  return PBL_FIELD_PREP(IDX_MASK, idx) | mirror;
}

static void prv_put(uint32_t ring_off, uint32_t pool_off, uint32_t size, const uint8_t *data,
                    size_t len) {
  struct ring *ring = prv_ring(ring_off);

  for (size_t i = 0U; i < len; i++) {
    s_sram.bytes[pool_off + PBL_FIELD_GET(IDX_MASK, ring->wr_idx)] = data[i];
    ring->wr_idx = prv_advance(ring->wr_idx, 1U, size);
  }
}

static void prv_ring_doorbell(unsigned int chan) {
  s_clients[chan]->rx_callback(s_clients[chan], nullptr);
}

/* The LCPU sends H4 bytes */
static void prv_lcpu_send(const uint8_t *data, size_t len) {
  prv_put(RX_RING, RX_POOL, RX_SIZE, data, len);
  prv_ring_doorbell(CHAN_RX);
}

static void prv_event(uint8_t code, const uint8_t *params, uint8_t len) {
  uint8_t pkt[3U + 255U] = {0x04U, code, len};

  memcpy(&pkt[3], params, len);
  prv_lcpu_send(pkt, 3U + len);
}

static void prv_connected(uint8_t air_mode, uint16_t rx_len, uint16_t tx_len) {
  uint8_t data[17] = {0};

  data[1] = (uint8_t)HANDLE;
  data[2] = (uint8_t)(HANDLE >> 8);
  data[12] = (uint8_t)rx_len;
  data[13] = (uint8_t)(rx_len >> 8);
  data[14] = (uint8_t)tx_len;
  data[15] = (uint8_t)(tx_len >> 8);
  data[16] = air_mode;
  prv_event(0x2cU, data, sizeof(data));
  s_rx_len = 0U;
}

static void prv_changed(uint16_t rx_len, uint16_t tx_len) {
  uint8_t data[9] = {0};

  data[1] = (uint8_t)HANDLE;
  data[2] = (uint8_t)(HANDLE >> 8);
  data[5] = (uint8_t)rx_len;
  data[6] = (uint8_t)(rx_len >> 8);
  data[7] = (uint8_t)tx_len;
  data[8] = (uint8_t)(tx_len >> 8);
  prv_event(0x2dU, data, sizeof(data));
  s_rx_len = 0U;
}

static void prv_disconnected(void) {
  const uint8_t data[] = {0U, (uint8_t)HANDLE, (uint8_t)(HANDLE >> 8), 0x13U};

  prv_event(0x05U, data, sizeof(data));
  s_rx_len = 0U;
}

/* The LCPU receives an audio packet */
static void prv_frame(uint8_t len, uint8_t status, uint8_t fill) {
  const uint8_t hdr[] = {len, status, 0U, 0U};
  uint8_t data[255];

  for (size_t i = 0U; i < len; i++) {
    data[i] = (uint8_t)(fill + i);
  }
  prv_put(DOWNLINK, DOWN_POOL, POOL_SIZE, hdr, sizeof(hdr));
  prv_put(DOWNLINK, DOWN_POOL, POOL_SIZE, data, len);
}

static void prv_assert_audio(size_t at, uint8_t len, uint8_t status, uint8_t fill) {
  const uint8_t *pkt = &s_rx[at];

  pbl_test_assert(at + 4U + len <= s_rx_len);
  pbl_test_assert_eq(pkt[0], 0x03);
  pbl_test_assert_eq(pkt[1], (uint8_t)HANDLE);
  pbl_test_assert_eq(pkt[2], (uint8_t)(HANDLE >> 8) | (status << 4));
  pbl_test_assert_eq(pkt[3], len);
  for (size_t i = 0U; i < len; i++) {
    pbl_test_assert_eq(pkt[4U + i], (uint8_t)(fill + i));
  }
}

/* What the LCPU reads, from the TX ring or the uplink ring */
static size_t prv_take(uint32_t ring_addr_off, uint8_t *pool, uint32_t size, struct ring *ring,
                       uint8_t *data, size_t len) {
  size_t got = 0U;
  uint32_t used;

  (void)ring_addr_off;
  while (got < len) {
    uint32_t rd = PBL_FIELD_GET(IDX_MASK, ring->rd_idx);
    uint32_t wr = PBL_FIELD_GET(IDX_MASK, ring->wr_idx);

    used = (rd == wr) ? (((ring->rd_idx ^ ring->wr_idx) & 0xffffU) ? size : 0U)
                      : ((wr > rd) ? wr - rd : size - (rd - wr));
    if (used == 0U) {
      break;
    }
    data[got++] = pool[rd];
    ring->rd_idx = prv_advance(ring->rd_idx, 1U, size);
  }

  return got;
}

static size_t prv_lcpu_read(uint8_t *data, size_t len) {
  return prv_take(0U, &s_ipc.bytes[20], TX_SIZE, (struct ring *)s_ipc.bytes, data, len);
}

/* The LCPU takes the doorbell, and the mailbox finds out */
static void prv_lcpu_take(void) {
  pbl_test_assert(s_in_flight);
  s_in_flight = s_queued;
  s_queued = false;
  s_clients[CHAN_TX]->tx_done(s_clients[CHAN_TX], nullptr, 0);
}

static void prv_lcpu_drain(void) {
  uint8_t data[TX_SIZE];

  (void)prv_lcpu_read(data, sizeof(data));
}

static size_t prv_uplink_read(uint8_t *data, size_t len) {
  return prv_take(0U, &s_sram.bytes[UP_POOL], POOL_SIZE, prv_ring(UPLINK), data, len);
}

static int prv_send(uint8_t type, const uint8_t *data, size_t len) {
  int ret = pbl_bt_hci_tx_begin(BT, type, len);

  if (ret != 0) {
    return ret;
  }
  ret = pbl_bt_hci_tx_write(BT, data, len);
  pbl_test_assert_eq(ret, 0);

  return pbl_bt_hci_tx_end(BT);
}

static int prv_send_audio(uint8_t len, uint8_t fill) {
  uint8_t pkt[3U + 255U] = {(uint8_t)HANDLE, (uint8_t)(HANDLE >> 8), len};

  for (size_t i = 0U; i < len; i++) {
    pkt[3U + i] = (uint8_t)(fill + i);
  }

  return prv_send(0x03U, pkt, 3U + len);
}

PBL_TEST_SETUP(bt_hci_sf32lb) {
  memset(s_sram.bytes, 0xa5, sizeof(s_sram.bytes));
  memset(s_ipc.bytes, 0, sizeof(s_ipc.bytes));
  s_sram_region = (struct pbl_mem_region){.base = (uintptr_t)s_sram.bytes, .size = SRAM_SIZE};
  s_ipc_region = (struct pbl_mem_region){.base = (uintptr_t)s_ipc.bytes, .size = IPC_SIZE};

  /* As the LCPU ROM sets its ring up */
  *prv_ring(RX_RING) = (struct ring){.size = RX_SIZE};

  s_lcpu_device_state = (struct pbl_device_state){0};
  s_bt_device_state = (struct pbl_device_state){0};
  s_lcpu_rproc_state.power = 0U;
  s_bt_bt_hci_state.open = false;
  s_bt_sf32lb_state = (struct pbl_bt_hci_sf32lb_state){0};
  s_sram_users = 0;
  s_starts = 0;
  s_stops = 0;
  s_doorbells = 0;
  s_idle_blocks = 0;
  s_now_ms = 0U;
  s_in_flight = false;
  s_queued = false;
  s_resends = 0;
  s_irq_locks = 0;
  s_timer = nullptr;
  s_stall_work = nullptr;
  s_report = nullptr;
  s_reports = 0;
  s_sram_gets = 0;
  s_on_wake = nullptr;
  s_rx_len = 0U;
  s_rx_room = SIZE_MAX;

  pbl_test_assert_eq(pbl_device_init(&BT->dev), 0);
  pbl_test_assert_eq(pbl_bt_hci_open(BT, prv_rx_cb, nullptr), 0);
}

PBL_TEST_TEARDOWN(bt_hci_sf32lb) {
  prv_disconnected();
  pbl_test_assert_eq(s_sram_users, 0);
  pbl_test_assert_eq(pbl_bt_hci_close(BT), 0);
  /* Left running, idle */
  pbl_test_assert_eq(s_starts, 1);
  pbl_test_assert_eq(s_idle_blocks, 0);
  /* And nothing wakes the system up */
  pbl_test_assert(s_timer == nullptr);
  pbl_test_assert(s_stall_work == nullptr);
  pbl_test_assert_eq(s_irq_locks, 0);
}

PBL_TEST(bt_hci_sf32lb, open_boots_the_lcpu) {
  pbl_test_assert_eq(s_starts, 1);
  pbl_test_assert_eq(s_sram_users, 0);
  pbl_test_assert(s_clients[CHAN_RX] != nullptr);
  pbl_test_assert(s_clients[CHAN_TX] != nullptr);
  pbl_test_assert(s_clients[CHAN_AUDIO_RX] != nullptr);

  /* Its configuration, with no identity address of its own */
  pbl_test_assert_eq(s_sram.words[NVDS / 4U], 0x4e564453U);
  pbl_test_assert_eq(s_sram.bytes[NVDS + 8U], 0x0d);

  pbl_test_assert_eq(((struct ring *)s_ipc.bytes)->size, TX_SIZE);
  pbl_test_assert_eq(prv_ring(DOWNLINK)->size, POOL_SIZE);
  pbl_test_assert_eq(prv_ring(UPLINK)->size, POOL_SIZE);
}

PBL_TEST(bt_hci_sf32lb, open_after_close_boots_the_lcpu_again) {
  pbl_test_assert_eq(pbl_bt_hci_close(BT), 0);
  pbl_test_assert_eq(s_starts, 1);
  pbl_test_assert(s_clients[CHAN_RX] == nullptr);

  pbl_test_assert_eq(s_stops, 0);
  pbl_test_assert_eq(pbl_bt_hci_open(BT, prv_rx_cb, nullptr), 0);
  pbl_test_assert_eq(s_stops, 1);
  pbl_test_assert_eq(s_starts, 1);
  pbl_test_assert(s_clients[CHAN_RX] != nullptr);
}

PBL_TEST(bt_hci_sf32lb, close_with_a_call_up_stops_the_lcpu) {
  prv_connected(AIR_TRANSPARENT, 60U, 60U);

  pbl_test_assert_eq(pbl_bt_hci_close(BT), 0);
  pbl_test_assert_eq(s_starts, 0);
  pbl_test_assert_eq(s_sram_users, 0);

  pbl_test_assert_eq(pbl_bt_hci_open(BT, prv_rx_cb, nullptr), 0);
  pbl_test_assert_eq(s_stops, 1);
  pbl_test_assert_eq(s_starts, 1);
}

PBL_TEST(bt_hci_sf32lb, hands_events_and_data_over) {
  const uint8_t evt[] = {0x04U, 0x0eU, 0x04U, 0x01U, 0x03U, 0x0cU, 0x00U};
  const uint8_t acl[] = {0x02U, 0x01U, 0x20U, 0x03U, 0x00U, 0xaaU, 0xbbU, 0xccU};
  const uint8_t iso[] = {0x05U, 0x01U, 0x00U, 0x02U, 0x40U, 0x11U, 0x22U};
  const uint8_t empty[] = {0x04U, 0x13U, 0x00U};

  prv_lcpu_send(evt, sizeof(evt));
  prv_assert_rx(evt, sizeof(evt));
  prv_lcpu_send(acl, sizeof(acl));
  prv_assert_rx(acl, sizeof(acl));
  /* Flags above the length of isochronous data */
  prv_lcpu_send(iso, sizeof(iso));
  prv_assert_rx(iso, sizeof(iso));
  prv_lcpu_send(empty, sizeof(empty));
  prv_assert_rx(empty, sizeof(empty));
}

PBL_TEST(bt_hci_sf32lb, takes_packets_in_pieces) {
  const uint8_t evt[] = {0x04U, 0x0fU, 0x04U, 0x00U, 0x01U, 0x05U, 0x04U};
  const uint8_t acl[] = {0x02U, 0x01U, 0x20U, 0x02U, 0x00U, 0xaaU, 0xbbU};

  prv_lcpu_send(evt, 2U);
  prv_lcpu_send(&evt[2], 3U);
  pbl_test_assert_eq(s_rx_len, 0);
  prv_lcpu_send(&evt[5], 2U);
  prv_assert_rx(evt, sizeof(evt));

  prv_lcpu_send(acl, 6U);
  prv_lcpu_send(&acl[6], 1U);
  prv_assert_rx(acl, sizeof(acl));
}

PBL_TEST(bt_hci_sf32lb, leaves_out_the_ready_event) {
  const uint8_t ready[] = {0x04U, 0x0eU, 0x04U, 0x01U, 0x11U, 0xfcU, 0x00U};
  const uint8_t evt[] = {0x04U, 0x0eU, 0x04U, 0x01U, 0x03U, 0x0cU, 0x00U};

  prv_lcpu_send(ready, sizeof(ready));
  prv_lcpu_send(evt, sizeof(evt));
  prv_assert_rx(evt, sizeof(evt));
}

PBL_TEST(bt_hci_sf32lb, skips_unknown_packet_types) {
  const uint8_t evt[] = {0x00U, 0x09U, 0x04U, 0x13U, 0x00U};

  prv_lcpu_send(evt, sizeof(evt));
  prv_assert_rx(&evt[2], 3U);
}

PBL_TEST(bt_hci_sf32lb, waits_for_room_in_the_host) {
  uint8_t acl[5U + 100U] = {0x02U, 0x01U, 0x20U, 100U, 0x00U};
  const uint8_t evt[] = {0x04U, 0x13U, 0x00U};

  for (size_t i = 0U; i < 100U; i++) {
    acl[5U + i] = (uint8_t)i;
  }

  s_rx_room = 2U;
  prv_lcpu_send(acl, sizeof(acl));
  prv_lcpu_send(evt, sizeof(evt));
  pbl_test_assert_eq(s_rx_len, 2);

  /* The rest stays in the ring for the controller to see */
  pbl_test_assert(prv_ring(RX_RING)->rd_idx != prv_ring(RX_RING)->wr_idx);

  s_rx_room = 50U;
  pbl_bt_hci_rx_resume(BT);
  pbl_test_assert_eq(s_rx_len, 52);

  s_rx_room = SIZE_MAX;
  pbl_bt_hci_rx_resume(BT);
  pbl_test_assert_eq(s_rx_len, sizeof(acl) + sizeof(evt));
  pbl_test_assert(memcmp(s_rx, acl, sizeof(acl)) == 0);
  pbl_test_assert(memcmp(&s_rx[sizeof(acl)], evt, sizeof(evt)) == 0);
  pbl_test_assert_eq(prv_ring(RX_RING)->rd_idx, prv_ring(RX_RING)->wr_idx);
}

PBL_TEST(bt_hci_sf32lb, packets_go_around_the_ring) {
  uint8_t evt[3U + 60U] = {0x04U, 0xffU, 60U};

  for (unsigned int i = 0U; i < 40U; i++) {
    memset(&evt[3], (int)i, 60U);
    prv_lcpu_send(evt, sizeof(evt));
    prv_assert_rx(evt, sizeof(evt));
  }
}

PBL_TEST(bt_hci_sf32lb, sends_packets) {
  const uint8_t cmd[] = {0x03U, 0x0cU, 0x00U};
  uint8_t got[8];

  pbl_test_assert_eq(prv_send(0x01U, cmd, sizeof(cmd)), 0);
  pbl_test_assert_eq(s_doorbells, 1);
  pbl_test_assert_eq(s_idle_blocks, 1);
  pbl_test_assert_eq(prv_lcpu_read(got, sizeof(got)), 4);
  pbl_test_assert_eq(got[0], 0x01);
  pbl_test_assert(memcmp(&got[1], cmd, sizeof(cmd)) == 0);

  /* The LCPU took it all: the system may sleep */
  prv_lcpu_take();
  pbl_test_assert_eq(s_idle_blocks, 0);
}

PBL_TEST(bt_hci_sf32lb, mailbox_busy_time_includes_open_wait_once_across_wrap) {
  const uint8_t cmd[] = {0x03U, 0x0cU, 0x00U};
  uint8_t got[8];

  s_now_ms = UINT32_MAX - 3U;
  pbl_test_assert_eq(prv_send(0x01U, cmd, sizeof(cmd)), 0);
  prv_pass_ms(6);
  pbl_test_assert_eq(pbl_bt_hci_sf32lb_busy_ms(BT), 6);
  prv_lcpu_take(); // An unanswered ring leaves the same wait open.
  prv_pass_ms(4);
  (void)prv_lcpu_read(got, sizeof(got));
  prv_lcpu_take();
  prv_pass_ms(2);
  pbl_test_assert_eq(pbl_bt_hci_sf32lb_busy_ms(BT), 10);
}

PBL_TEST(bt_hci_sf32lb, rings_again_for_what_is_left) {
  const uint8_t cmd[] = {0x03U, 0x0cU, 0x00U};
  uint8_t got[8];

  pbl_test_assert_eq(prv_send(0x01U, cmd, sizeof(cmd)), 0);
  prv_lcpu_take();
  pbl_test_assert_eq(s_doorbells, 2);
  pbl_test_assert_eq(s_idle_blocks, 1);

  (void)prv_lcpu_read(got, sizeof(got));
  prv_lcpu_take();
  pbl_test_assert_eq(s_idle_blocks, 0);
}

PBL_TEST(bt_hci_sf32lb, writes_no_packet_that_does_not_fit) {
  static uint8_t data[TX_SIZE];
  uint8_t got[TX_SIZE];

  pbl_test_assert_eq(pbl_bt_hci_tx_begin(BT, 0x02U, TX_SIZE), -EMSGSIZE);

  pbl_test_assert_eq(prv_send(0x02U, data, 400U), 0);
  pbl_test_assert_eq(pbl_bt_hci_tx_begin(BT, 0x02U, 200U), -ETIMEDOUT);
  pbl_test_assert_eq(prv_lcpu_read(got, sizeof(got)), 401);

  pbl_test_assert_eq(prv_send(0x02U, data, 200U), 0);
  pbl_test_assert_eq(prv_lcpu_read(got, sizeof(got)), 201);
  prv_lcpu_take();
}

PBL_TEST(bt_hci_sf32lb, nothing_without_a_connection) {
  prv_frame(60U, 0U, 1U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(s_rx_len, 0);
  pbl_test_assert_eq(prv_send_audio(60U, 1U), -ENOTCONN);
}

PBL_TEST(bt_hci_sf32lb, hands_audio_over) {
  /* The controller codes narrowband speech: samples take twice the room */
  prv_connected(AIR_CVSD, 30U, 30U);
  pbl_test_assert_eq(s_sram_users, 1);

  prv_frame(60U, 0U, 1U);
  prv_frame(60U, 2U, 9U);
  prv_ring_doorbell(CHAN_AUDIO_RX);

  pbl_test_assert_eq(s_rx_len, 2U * 64U);
  prv_assert_audio(0U, 60U, 0U, 1U);
  prv_assert_audio(64U, 60U, 2U, 9U);
  pbl_test_assert_eq(prv_ring(DOWNLINK)->rd_idx, prv_ring(DOWNLINK)->wr_idx);
}

PBL_TEST(bt_hci_sf32lb, waits_for_a_whole_frame) {
  const uint8_t hdr[] = {60U, 0U, 0U, 0U};
  uint8_t data[60];

  for (size_t i = 0U; i < sizeof(data); i++) {
    data[i] = (uint8_t)(1U + i);
  }

  prv_connected(AIR_TRANSPARENT, 60U, 60U);
  prv_put(DOWNLINK, DOWN_POOL, POOL_SIZE, hdr, 2U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  prv_put(DOWNLINK, DOWN_POOL, POOL_SIZE, &hdr[2], 2U);
  prv_put(DOWNLINK, DOWN_POOL, POOL_SIZE, data, 59U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(s_rx_len, 0);
  pbl_test_assert_eq(prv_ring(DOWNLINK)->rd_idx, 0);

  prv_put(DOWNLINK, DOWN_POOL, POOL_SIZE, &data[59], 1U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  prv_assert_audio(0U, 60U, 0U, 1U);
}

PBL_TEST(bt_hci_sf32lb, audio_goes_between_packets) {
  const uint8_t evt[] = {0x04U, 0x13U, 0x05U, 0x01U, 0x01U, 0x00U, 0x01U, 0x00U};

  prv_connected(AIR_TRANSPARENT, 60U, 60U);

  prv_lcpu_send(evt, 4U);
  prv_frame(60U, 0U, 1U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(s_rx_len, 0);

  prv_lcpu_send(&evt[4], 4U);
  pbl_test_assert_eq(s_rx_len, sizeof(evt) + 64U);
  pbl_test_assert(memcmp(s_rx, evt, sizeof(evt)) == 0);
  prv_assert_audio(sizeof(evt), 60U, 0U, 1U);
}

PBL_TEST(bt_hci_sf32lb, audio_waits_for_room_in_the_host) {
  prv_connected(AIR_TRANSPARENT, 60U, 60U);

  s_rx_room = 10U;
  prv_frame(60U, 0U, 1U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(s_rx_len, 10);

  s_rx_room = SIZE_MAX;
  pbl_bt_hci_rx_resume(BT);
  prv_assert_audio(0U, 60U, 0U, 1U);
  pbl_test_assert_eq(s_rx_len, 64);
}

PBL_TEST(bt_hci_sf32lb, frames_go_around_the_ring) {
  prv_connected(AIR_TRANSPARENT, 60U, 60U);

  for (unsigned int i = 0U; i < 40U; i++) {
    s_rx_len = 0U;
    prv_frame(60U, i % 4U, (uint8_t)i);
    prv_ring_doorbell(CHAN_AUDIO_RX);
    prv_assert_audio(0U, 60U, i % 4U, (uint8_t)i);
    pbl_test_assert_eq(s_rx_len, 64);
  }
}

PBL_TEST(bt_hci_sf32lb, a_bad_header_starts_over) {
  prv_connected(AIR_TRANSPARENT, 60U, 60U);

  /* Not the length of the connection, then a status there is not */
  prv_frame(48U, 0U, 1U);
  prv_frame(60U, 0U, 2U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(s_rx_len, 0);
  pbl_test_assert_eq(prv_ring(DOWNLINK)->rd_idx, prv_ring(DOWNLINK)->wr_idx);

  prv_frame(60U, 4U, 3U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(s_rx_len, 0);

  prv_frame(60U, 0U, 4U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(s_rx_len, 64);
  prv_assert_audio(0U, 60U, 0U, 4U);
}

PBL_TEST(bt_hci_sf32lb, indexes_out_of_the_pool_are_not_followed) {
  struct ring *ring = prv_ring(DOWNLINK);
  uint32_t wr;

  prv_connected(AIR_TRANSPARENT, 60U, 60U);
  prv_frame(60U, 0U, 1U);
  wr = ring->wr_idx;

  /* The index of the controller: nothing is read, and the index of the host stays */
  ring->wr_idx = PBL_FIELD_PREP(IDX_MASK, POOL_SIZE);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(ring->rd_idx, 0);

  /* The index of the host: it starts over from where the controller is */
  ring->wr_idx = wr;
  ring->rd_idx = PBL_FIELD_PREP(IDX_MASK, 0xfff0U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(ring->rd_idx, wr);
  pbl_test_assert_eq(s_rx_len, 0);

  prv_frame(60U, 0U, 2U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  prv_assert_audio(0U, 60U, 0U, 2U);
}

PBL_TEST(bt_hci_sf32lb, follows_a_change_of_length) {
  prv_connected(AIR_TRANSPARENT, 60U, 60U);
  prv_changed(30U, 30U);

  prv_frame(30U, 0U, 10U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  prv_assert_audio(0U, 30U, 0U, 10U);
}

PBL_TEST(bt_hci_sf32lb, a_change_keeps_the_room_samples_take) {
  prv_connected(AIR_CVSD, 30U, 30U);
  prv_changed(24U, 24U);
  prv_frame(48U, 0U, 1U);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  prv_assert_audio(0U, 48U, 0U, 1U);
}

PBL_TEST(bt_hci_sf32lb, lengths_that_cannot_be_carried_stop_the_audio) {
  prv_connected(AIR_TRANSPARENT, 60U, 60U);
  prv_changed(60U, 30U);
  pbl_test_assert_eq(s_sram_users, 0);
  pbl_test_assert_eq(prv_send_audio(60U, 1U), -ENOTCONN);
}

PBL_TEST(bt_hci_sf32lb, sends_audio) {
  uint8_t data[60];

  prv_connected(AIR_TRANSPARENT, 60U, 60U);

  /* Around the ring, with nothing on the HCI ring */
  for (unsigned int i = 0U; i < 40U; i++) {
    pbl_test_assert_eq(prv_send_audio(60U, (uint8_t)i), 0);
    pbl_test_assert_eq(prv_uplink_read(data, sizeof(data)), 60);
    for (size_t n = 0U; n < sizeof(data); n++) {
      pbl_test_assert_eq(data[n], (uint8_t)(i + n));
    }
  }
  pbl_test_assert_eq(s_doorbells, 0);
}

PBL_TEST(bt_hci_sf32lb, does_not_send_more_audio_than_the_controller_keeps_up_with) {
  uint8_t data[60];

  prv_connected(AIR_TRANSPARENT, 60U, 60U);

  pbl_test_assert_eq(prv_send_audio(60U, 1U), 0);
  pbl_test_assert_eq(prv_send_audio(60U, 2U), 0);
  pbl_test_assert_eq(prv_send_audio(60U, 3U), -ENOBUFS);

  pbl_test_assert_eq(prv_uplink_read(data, sizeof(data)), 60);
  pbl_test_assert_eq(data[0], 1);
  pbl_test_assert_eq(prv_send_audio(60U, 5U), 0);
  pbl_test_assert_eq(prv_uplink_read(data, sizeof(data)), 60);
  pbl_test_assert_eq(data[0], 2);
  pbl_test_assert_eq(prv_uplink_read(data, sizeof(data)), 60);
  pbl_test_assert_eq(data[0], 5);
}

PBL_TEST(bt_hci_sf32lb, rejects_audio_that_is_not_whole) {
  const uint8_t pkt[] = {(uint8_t)HANDLE, (uint8_t)(HANDLE >> 8), 4U, 1U, 2U};

  prv_connected(AIR_TRANSPARENT, 60U, 60U);
  pbl_test_assert_eq(prv_send(0x03U, pkt, 2U), -EINVAL);
  pbl_test_assert_eq(prv_send(0x03U, pkt, sizeof(pkt)), -EINVAL);
}

PBL_TEST(bt_hci_sf32lb, a_reset_of_the_controller_ends_the_audio) {
  const uint8_t data[] = {1U, 0x03U, 0x0cU, 0U};

  prv_connected(AIR_TRANSPARENT, 60U, 60U);
  prv_frame(60U, 0U, 1U);
  prv_event(0x0eU, data, sizeof(data));
  s_rx_len = 0U;

  pbl_test_assert_eq(s_sram_users, 0);
  pbl_test_assert_eq(prv_ring(DOWNLINK)->wr_idx, 0);
  prv_ring_doorbell(CHAN_AUDIO_RX);
  pbl_test_assert_eq(s_rx_len, 0);
}

static const uint8_t s_cmd[] = {0x03U, 0x0cU, 0x00U};

/* The first packet after a boot is given longer: have it done with */
static void prv_first_packet(void) {
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_lcpu_drain();
  prv_lcpu_take();
  pbl_test_assert(s_timer == nullptr);
}

PBL_TEST(bt_hci_sf32lb, waits_for_the_lcpu_to_come_up) {
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_pass_ms(499U);
  prv_assert_stalls(0U, 0U, 0U, 0U, 0U);
  prv_pass_ms(2U);
  prv_assert_stalls(1U, 0U, 0U, 0U, 1U);
  prv_lcpu_drain();
  prv_lcpu_take();
}

PBL_TEST(bt_hci_sf32lb, a_queued_doorbell_missed_with_nothing_to_read_is_rung_again) {
  prv_first_packet();
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  /* Both read for the first doorbell; the second is rung as the first is done, and missed */
  prv_lcpu_drain();
  prv_lcpu_take();
  pbl_test_assert(s_in_flight);
  pbl_test_assert_eq(s_idle_blocks, 1);
  prv_pass_ms(120U);
  prv_assert_stalls(1U, 0U, 1U, 0U, 1U);
  prv_lcpu_take();
  prv_assert_stalls(1U, 0U, 1U, 1U, 1U);
  pbl_test_assert(!s_in_flight);
  pbl_test_assert_eq(s_idle_blocks, 0);
}

PBL_TEST(bt_hci_sf32lb, a_stall_that_lasts_is_reported_before_the_host_gives_up) {
  prv_first_packet();
  pbl_bt_hci_sf32lb_set_stall_cb(BT, prv_count_report);

  /* A short one uses up the report of the minute */
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_pass_ms(60U);
  prv_lcpu_drain();
  prv_lcpu_take();
  prv_pass_ms(1U);
  pbl_test_assert_eq(s_reports, 1);

  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_pass_ms(300U);
  pbl_test_assert_eq(s_reports, 1);
  prv_pass_ms(1200U);
  pbl_test_assert_eq(s_reports, 2);

  /* Its end is not left for the minute either */
  prv_lcpu_drain();
  prv_lcpu_take();
  prv_pass_ms(1001U);
  pbl_test_assert_eq(s_reports, 3);
}

PBL_TEST(bt_hci_sf32lb, a_late_retry_leaves_an_lcpu_that_reads_alone) {
  static uint8_t data[100];
  uint8_t got[50];

  prv_first_packet();
  pbl_test_assert_eq(prv_send(0x02U, data, sizeof(data)), 0);
  s_now_ms += 51U;
  prv_timer_expire();
  /* It reads on, some, before the thread gets to run */
  (void)prv_lcpu_read(got, sizeof(got));
  prv_lcpu_take();
  prv_run_stall_work();
  prv_assert_stalls(1U, 0U, 0U, 1U, 0U);
  pbl_test_assert_eq(s_resends, 0);
  pbl_test_assert(s_timer != nullptr);
  pbl_test_assert_eq(s_sram_users, 0);
  prv_lcpu_drain();
  prv_lcpu_take();
}

PBL_TEST(bt_hci_sf32lb, nothing_is_watched_once_the_lcpu_took_it_all) {
  for (int i = 0; i < 20; i++) {
    pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
    pbl_test_assert(s_timer != nullptr);
    prv_pass_ms(2U);
    prv_lcpu_drain();
    prv_lcpu_take();
    pbl_test_assert(s_timer == nullptr);
    pbl_test_assert_eq(s_idle_blocks, 0);
    prv_pass_ms(200U);
  }

  prv_assert_stalls(0U, 0U, 0U, 0U, 0U);
  pbl_test_assert(s_report == nullptr);
  pbl_test_assert_eq(s_resends, 0);
}

PBL_TEST(bt_hci_sf32lb, rings_again_for_a_missed_doorbell) {
  uint8_t got[8];

  prv_first_packet();
  pbl_bt_hci_sf32lb_set_stall_cb(BT, prv_count_report);
  s_sram_gets = 0;
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_pass_ms(49U);
  pbl_test_assert_eq(s_resends, 0);
  /* The next packet waits behind the doorbell, and does not put the retry off */
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_pass_ms(2U);
  pbl_test_assert_eq(s_resends, 1);
  pbl_test_assert_eq(s_sram_gets, 1);
  /* Kept awake until it takes it */
  pbl_test_assert_eq(s_sram_users, 1);
  prv_assert_stalls(1U, 0U, 0U, 0U, 1U);

  /* Both packets, whole */
  pbl_test_assert_eq(prv_lcpu_read(got, sizeof(got)), 8);
  pbl_test_assert(memcmp(&got[1], s_cmd, sizeof(s_cmd)) == 0);
  pbl_test_assert(memcmp(&got[5], s_cmd, sizeof(s_cmd)) == 0);
  prv_lcpu_take();
  prv_assert_stalls(1U, 0U, 0U, 1U, 1U);
  pbl_test_assert_eq(s_sram_users, 0);
  /* And the doorbell of the second */
  prv_lcpu_take();
  prv_assert_stalls(1U, 0U, 0U, 1U, 1U);
  pbl_test_assert_eq(s_idle_blocks, 0);
  pbl_test_assert(s_timer == nullptr);
  prv_pass_ms(1U);
  pbl_test_assert_eq(s_reports, 1);
}

PBL_TEST(bt_hci_sf32lb, rings_less_and_less_for_doorbells_missed_again) {
  prv_first_packet();
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);

  /* Six rings before the host gives up, at 50, 100, 200, 400, 800 and 1600 ms */
  prv_pass_ms(1999U);
  pbl_test_assert_eq(s_resends, 6);
  /* Then every second. One stall, however long. */
  prv_pass_ms(10000U);
  pbl_test_assert(s_resends >= 15 && s_resends <= 17);
  prv_assert_stalls(1U, 0U, 0U, 0U, (uint32_t)s_resends);

  prv_lcpu_drain();
  prv_lcpu_take();
  prv_assert_stalls(1U, 0U, 0U, 1U, (uint32_t)s_resends);

  /* The next one starts over */
  s_resends = 0;
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_pass_ms(101U);
  pbl_test_assert_eq(s_resends, 2);
  prv_lcpu_drain();
  prv_lcpu_take();
}

PBL_TEST(bt_hci_sf32lb, waking_the_lcpu_may_be_enough) {
  prv_first_packet();
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  s_on_wake = prv_lcpu_drain;
  prv_pass_ms(51U);
  prv_assert_stalls(1U, 0U, 0U, 1U, 0U);
  pbl_test_assert_eq(s_resends, 0);
  prv_lcpu_take();
  pbl_test_assert(s_timer == nullptr);
}

PBL_TEST(bt_hci_sf32lb, tells_a_doorbell_taken_without_a_read) {
  prv_first_packet();
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  for (int i = 0; i < 51; i++) {
    prv_lcpu_take();
    prv_pass_ms(1U);
  }
  prv_assert_stalls(1U, 1U, 0U, 0U, 1U);
  prv_lcpu_drain();
  prv_lcpu_take();
  prv_assert_stalls(1U, 1U, 0U, 1U, 1U);
}

PBL_TEST(bt_hci_sf32lb, a_missed_doorbell_with_nothing_to_read_lets_the_system_sleep) {
  prv_first_packet();
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_pass_ms(1U);
  /* Read, for an earlier doorbell */
  prv_lcpu_drain();
  prv_pass_ms(120U);
  prv_assert_stalls(1U, 0U, 1U, 0U, 1U);
  prv_lcpu_take();
  prv_assert_stalls(1U, 0U, 1U, 1U, 1U);
  pbl_test_assert_eq(s_idle_blocks, 0);
}

PBL_TEST(bt_hci_sf32lb, a_busy_lcpu_is_not_stalled) {
  static uint8_t data[255];
  uint8_t got[256];

  prv_first_packet();
  /* Never empty, and at each expiry the index is back where it was: 1024 bytes, two laps. The
   * doorbells tell it moved. */
  pbl_test_assert_eq(prv_send(0x02U, data, sizeof(data)), 0);
  for (int i = 0; i < 100; i++) {
    pbl_test_assert_eq(prv_send(0x02U, data, sizeof(data)), 0);
    pbl_test_assert_eq(prv_lcpu_read(got, sizeof(got)), sizeof(got));
    prv_lcpu_take();
    if (i % 4 == 3) {
      prv_pass_ms(50U);
    }
  }
  prv_assert_stalls(0U, 0U, 0U, 0U, 0U);
  prv_lcpu_drain();
  prv_lcpu_take();
}

PBL_TEST(bt_hci_sf32lb, reports_stalls_once_a_minute) {
  prv_first_packet();
  pbl_bt_hci_sf32lb_set_stall_cb(BT, prv_count_report);

  for (int i = 0; i < 100; i++) {
    pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
    prv_pass_ms(60U);
    prv_lcpu_drain();
    prv_lcpu_take();
    prv_pass_ms(40U);
  }
  prv_assert_stalls(100U, 0U, 0U, 100U, 100U);
  pbl_test_assert_eq(s_reports, 1);

  prv_pass_ms(60000U);
  pbl_test_assert_eq(s_reports, 2);
  /* And not at all with nothing new */
  prv_pass_ms(300000U);
  pbl_test_assert_eq(s_reports, 2);
}

PBL_TEST(bt_hci_sf32lb, close_ends_the_watch) {
  prv_first_packet();
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_pass_ms(120U);
  pbl_test_assert_eq(s_resends, 2);

  pbl_test_assert_eq(pbl_bt_hci_close(BT), 0);
  pbl_test_assert(s_timer == nullptr);
  pbl_test_assert_eq(s_idle_blocks, 0);
  prv_pass_ms(5000U);
  pbl_test_assert_eq(s_resends, 2);
  /* The LCPU did not recover from it, and the count outlives the restart */
  prv_assert_stalls(1U, 0U, 0U, 0U, 2U);

  pbl_test_assert_eq(pbl_bt_hci_open(BT, prv_rx_cb, nullptr), 0);
  prv_pass_ms(5000U);
  pbl_test_assert_eq(s_resends, 2);
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  prv_pass_ms(10U);
  prv_lcpu_drain();
  prv_lcpu_take();
  prv_assert_stalls(1U, 0U, 0U, 0U, 2U);
}

static void prv_close_hci(void) {
  pbl_test_assert_eq(pbl_bt_hci_close(BT), 0);
}

static void prv_restart_hci(void) {
  prv_close_hci();
  pbl_test_assert_eq(pbl_bt_hci_open(BT, prv_rx_cb, nullptr), 0);
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
}

PBL_TEST(bt_hci_sf32lb, close_while_the_lcpu_is_woken) {
  prv_first_packet();
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  s_on_wake = prv_close_hci;
  prv_pass_ms(60U);
  pbl_test_assert_eq(s_resends, 0);
  pbl_test_assert(s_timer == nullptr);
  pbl_test_assert_eq(s_sram_users, 0);

  pbl_test_assert_eq(pbl_bt_hci_open(BT, prv_rx_cb, nullptr), 0);
}

PBL_TEST(bt_hci_sf32lb, restart_while_the_lcpu_is_woken) {
  prv_first_packet();
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  s_on_wake = prv_restart_hci;
  prv_pass_ms(60U);
  /* The new packet gets its own time */
  pbl_test_assert_eq(s_resends, 0);
  pbl_test_assert(s_timer != nullptr);
  pbl_test_assert_eq(s_sram_users, 0);
  prv_lcpu_drain();
  prv_lcpu_take();
  prv_assert_stalls(1U, 0U, 0U, 0U, 0U);
}

PBL_TEST(bt_hci_sf32lb, an_expiry_that_races_with_the_drain_does_nothing) {
  struct pbl_timer *timer;

  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  timer = s_timer;
  prv_lcpu_drain();
  prv_lcpu_take();
  timer->fn(timer);
  pbl_test_assert(s_timer == nullptr);
  pbl_test_assert(s_stall_work == nullptr);

  /* Nor one of a watch started again */
  pbl_test_assert_eq(prv_send(0x01U, s_cmd, sizeof(s_cmd)), 0);
  timer->fn(timer);
  pbl_test_assert(s_stall_work == nullptr);
  prv_assert_stalls(0U, 0U, 0U, 0U, 0U);
  prv_lcpu_drain();
  prv_lcpu_take();
}
