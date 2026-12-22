/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Lightweight FQ-CoDel (RFC 8289 drop state machine), flow hashing, DRR
 * quantum per flow and WRR across eight classes, with optional shaper credit.
 * Time is supplied in microseconds by the caller (host tests use a simulated
 * clock, firmware converts mcycle).
 */
#ifndef ALGO_SQM_H
#define ALGO_SQM_H

#include <stdint.h>

#define NPU_SQM_CLASSES      8u
#define NPU_SQM_FLOWS        64u
#define NPU_SQM_FLOWS_PER_CLASS 8u
#define NPU_SQM_QUEUE_CAP    8u

#define NPU_SQM_OK           0
#define NPU_SQM_DROP_LIMIT   1
#define NPU_SQM_DROP_FLOWLIM 2
#define NPU_SQM_DROP_AQM     3

struct npu_sqm_pkt {
    uint32_t cookie;      /* opaque handle owned by the caller */
    uint32_t enqueue_us;
    uint16_t len;
    uint16_t flow;
};

struct npu_sqm_codel {
    uint32_t first_above_us;
    uint32_t drop_next_us;
    uint32_t count;
    uint8_t  dropping;
    uint8_t  above;
    uint8_t  pad[2];
    uint32_t drops;
};

struct npu_sqm_flow {
    struct npu_sqm_pkt q[NPU_SQM_QUEUE_CAP];
    uint8_t  head;
    uint8_t  count;
    uint8_t  pad[2];
    uint32_t deficit;         /* signed DRR deficit, bytes */
    uint32_t backlog_bytes;
    struct npu_sqm_codel codel;
};

struct npu_sqm {
    uint32_t target_us;
    uint32_t interval_us;
    uint32_t quantum;
    uint32_t weights[NPU_SQM_CLASSES];
    uint32_t shaper_bps;
    uint32_t limit_pkts;
    uint32_t flow_limit_pkts;
    uint32_t burst_bytes;
    uint32_t total_pkts;
    uint32_t total_drops;
    uint32_t aqm_drops;
    uint32_t cur_class;
    uint32_t class_used;
    uint32_t class_budget;
    uint32_t flow_rr[NPU_SQM_CLASSES];
    uint64_t credit_q8;       /* shaper credit in bytes * 256 */
    uint32_t credit_last_us;
    uint32_t credit_init;
    struct npu_sqm_flow flows[NPU_SQM_FLOWS];
};

struct npu_sqm_out {
    uint32_t cookie;
    uint32_t flow;
    uint16_t len;
    uint16_t class_id;
};

void npu_sqm_init(struct npu_sqm *s, uint32_t target_us, uint32_t interval_us,
                  uint32_t quantum, uint32_t shaper_bps, uint32_t limit_pkts,
                  uint32_t flow_limit_pkts);
void npu_sqm_set_weights(struct npu_sqm *s, const uint32_t weights[NPU_SQM_CLASSES]);
uint32_t npu_flow_hash(uint32_t proto, const uint8_t src[4], const uint8_t dst[4],
                       uint16_t sport, uint16_t dport, uint32_t seed);
uint32_t npu_flow_index(uint32_t hash);
int npu_sqm_enqueue(struct npu_sqm *s, uint32_t cookie, uint16_t len,
                    uint32_t flow, uint32_t now_us);
int npu_sqm_dequeue(struct npu_sqm *s, uint32_t now_us, struct npu_sqm_out *out);
uint32_t npu_isqrt32(uint32_t x);
uint64_t npu_shaper_credit(struct npu_sqm *s, uint32_t now_us);

/*
 * Clean-room RFC 9332 DualPI2 L4S ECN Marking Engine (Q16.16 fixed-point).
 * Reads live QDMA hardware queue depth (0x1FB55100/04 LAN, 0x1FB57100/04 WAN)
 * and computes L4S mark probability p_L = min(1, k * p) and Classic
 * probability p_C = p^2, emitting a 16-bit inline Bridge header patch to set
 * IPv4 ToS / IPv6 TC ECN bits to CE (0b11) with zero packet copy.
 */
#define NPU_DUALPI2_ACT_PASS      0
#define NPU_DUALPI2_ACT_MARK_CE   1
#define NPU_DUALPI2_ACT_DROP      2

struct npu_dualpi2 {
    uint32_t enabled;
    uint32_t target_us;       /* Default 15000 us */
    uint32_t tupdate_us;      /* Default 16000 us */
    uint32_t alpha_q16;       /* Proportional gain Q16.16 (default 0.16 * 65536) */
    uint32_t beta_q16;        /* Integral gain Q16.16 (default 3.2 * 65536) */
    uint32_t k_factor;        /* Coupling factor k (default 2) */
    uint32_t qdepth_scale_us; /* us per queued QDMA descriptor (default 12) */
    uint32_t last_update_us;
    uint32_t prev_qdelay_us;
    uint32_t prob_q16;        /* Base probability p in [0..65536] */
    uint32_t prng;
    uint32_t l4s_pkts;
    uint32_t l4s_ce_marked;
    uint32_t classic_pkts;
    uint32_t classic_marked;
    uint32_t last_qdepth;
    uint32_t last_qdelay_us;
    uint32_t bridge_patches;
};

void npu_dualpi2_init(struct npu_dualpi2 *dp);
void npu_dualpi2_pi_update(struct npu_dualpi2 *dp, uint32_t qdepth,
                           uint32_t now_us);
/*
 * Evaluate a packet's 2-bit ECN codepoint (0=Not-ECT, 1=ECT(1)/L4S,
 * 2=ECT(0)/Classic, 3=CE) and return NPU_DUALPI2_ACT_*.
 */
int npu_dualpi2_eval_ecn(struct npu_dualpi2 *dp, uint8_t ecn_bits);
/*
 * Compute a 16-bit Bridge inline header patch (offset + new big-endian 16-bit
 * word + optional IPv4 incremental checksum patch) to mark an Ethernet frame
 * CE (0b11).  Returns number of 16-bit patches written to out_off/out_val (0..2).
 */
int npu_dualpi2_build_ce_patches(const uint8_t *frame, uint32_t len,
                                 uint16_t out_off[2], uint16_t out_be16[2]);

#endif /* ALGO_SQM_H */
