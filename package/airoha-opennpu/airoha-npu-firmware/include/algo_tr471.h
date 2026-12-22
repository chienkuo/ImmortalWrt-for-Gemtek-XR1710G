/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room BBF TR-471 (OB-UDPST) 10G wire-speed UDP pacing, sequence/loss
 * tracking, and One-Way Delay Variation (OWDV) algorithm.
 * Host-testable (pure C11, zero MMIO).
 */
#ifndef ALGO_TR471_H
#define ALGO_TR471_H

#include <stdint.h>
#include "airoha_npu_mbox.h"

#define NPU_TR471_MIN_PAYLOAD   64u
#define NPU_TR471_MAX_PAYLOAD   1472u
#define NPU_TR471_MAX_RATE_MBPS 10000u
#define NPU_TR471_ETH_OVERHEAD  42u /* 14B Eth + 20B IPv4 + 8B UDP */

struct npu_tr471_state {
    struct airoha_npu_tr471_cfg cfg;
    uint32_t active;
    uint32_t cpu_mhz;
    uint64_t start_cyc;
    uint64_t end_cyc;
    uint64_t next_tx_cyc;
    uint64_t cyc_per_pkt;
    uint32_t tx_seq;
    uint32_t rx_expect_seq;
    uint8_t  rx_seen_any;
    uint8_t  pad[3];
    uint64_t tx_pkts;
    uint64_t tx_bytes;
    uint64_t rx_pkts;
    uint64_t rx_bytes;
    uint32_t rx_lost;
    uint32_t rx_ooo;
    uint64_t owdv_sum_us;
    uint32_t owdv_min_us;
    uint32_t owdv_max_us;
    uint32_t owdv_samples;
    int64_t  base_delay_us;
    uint8_t  base_delay_set;
    uint8_t  pad2[3];
};

void npu_tr471_init(struct npu_tr471_state *st, uint32_t cpu_mhz);
int  npu_tr471_start(struct npu_tr471_state *st,
                     const struct airoha_npu_tr471_cfg *cfg,
                     uint64_t now_cyc);
void npu_tr471_stop(struct npu_tr471_state *st);
/* Returns number of packets due for transmission (capped at max_burst). */
uint32_t npu_tr471_tx_due(struct npu_tr471_state *st, uint64_t now_cyc,
                          uint32_t max_burst);
/* Ingest an incoming TR-471 UDP packet sample (seq, tx_ts_us, rx_ts_us). */
void npu_tr471_rx_ingest(struct npu_tr471_state *st, uint32_t seq,
                         uint32_t payload_len, uint32_t tx_ts_us,
                         uint32_t rx_ts_us);
void npu_tr471_get_stats(const struct npu_tr471_state *st, uint64_t now_cyc,
                         uint32_t hart_id, struct airoha_npu_tr471_stats *out);

#endif /* ALGO_TR471_H */
