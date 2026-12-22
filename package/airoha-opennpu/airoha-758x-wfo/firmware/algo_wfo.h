/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef ALGO_WFO_H
#define ALGO_WFO_H

#include <stdint.h>
#include "wfo_protocol.h"

#define WFO_DECIDE_PASS       0
#define WFO_DECIDE_DROP_LIMIT 1
#define WFO_DECIDE_DROP_AQM   2

/*
 * Decide one LAN/TDMA-to-WiFi frame of a station.  The caller supplies the
 * frame length and current microsecond timestamp after updating site->done.
 * Returns WFO_DECIDE_*; on PASS the caller increments site->sent and sets
 * site->oldest_us when the queue was empty.
 */
int npu_wfo_site_decide(struct npu_wfo_site *site, uint32_t len, uint32_t now_us);
void npu_wfo_site_reset_state(struct npu_wfo_site *site);
int npu_wfo_tx_coalesce_check(const struct npu_wfo_ctrl *ctrl);

/* Reject WDS / Mesh AP_VLAN interface offload so frames stay on SW bridge. */
uint32_t npu_wfo_iftype_check(uint32_t iftype, uint32_t sta_flags);

/* Bounded clean-room BA (Kite) / RRO (Eagle) session state machine. */
void npu_wfo_ba_init(struct wfo_ba_table *tbl);
uint32_t npu_wfo_ba_add(struct wfo_ba_table *tbl,
                        const struct wfo_ba_session_op *op);
uint32_t npu_wfo_ba_del(struct wfo_ba_table *tbl, uint32_t wcid, uint32_t tid);
uint32_t npu_wfo_ba_flush(struct wfo_ba_table *tbl, uint32_t wcid);
uint32_t npu_wfo_ba_lookup(const struct wfo_ba_table *tbl,
                           uint32_t wcid, uint32_t tid,
                           struct wfo_ba_session_entry *out);
uint32_t npu_wfo_ba_record_rx(struct wfo_ba_table *tbl,
                              uint32_t wcid, uint32_t tid, uint32_t seq);

#endif /* ALGO_WFO_H */
