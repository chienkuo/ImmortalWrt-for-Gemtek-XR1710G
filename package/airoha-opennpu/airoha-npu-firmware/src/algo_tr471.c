/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room BBF TR-471 (OB-UDPST) 10G wire-speed UDP generator pacing and
 * One-Way Delay Variation (OWDV) telemetry engine.
 */
#include "algo_tr471.h"

static void tr471_zero(void *dst, uint32_t len)
{
    uint8_t *p = (uint8_t *)dst;
    uint32_t i;

    for (i = 0u; i < len; i++)
        p[i] = 0u;
}

void npu_tr471_init(struct npu_tr471_state *st, uint32_t cpu_mhz)
{
    if (!st)
        return;
    tr471_zero(st, sizeof(*st));
    st->cpu_mhz = cpu_mhz ? cpu_mhz : 800u;
    st->owdv_min_us = 0xFFFFFFFFu;
}

int npu_tr471_start(struct npu_tr471_state *st,
                    const struct airoha_npu_tr471_cfg *cfg,
                    uint64_t now_cyc)
{
    uint64_t frame_bits;
    uint64_t rate_bps;
    uint64_t cyc_per_sec;
    uint32_t cpu_mhz;

    if (!st || !cfg)
        return -1;
    if (cfg->rate_mbps == 0u || cfg->rate_mbps > NPU_TR471_MAX_RATE_MBPS)
        return -1;
    if (cfg->payload_bytes < NPU_TR471_MIN_PAYLOAD ||
        cfg->payload_bytes > NPU_TR471_MAX_PAYLOAD)
        return -1;

    cpu_mhz = st->cpu_mhz ? st->cpu_mhz : 800u;
    tr471_zero(st, sizeof(*st));
    st->cpu_mhz = cpu_mhz;
    st->cfg = *cfg;
    st->owdv_min_us = 0xFFFFFFFFu;

    /* Account for L2+L3+UDP frame bits so target rate matches wire L2/L3 load. */
    frame_bits = ((uint64_t)cfg->payload_bytes + NPU_TR471_ETH_OVERHEAD) * 8ULL;
    rate_bps = (uint64_t)cfg->rate_mbps * 1000000ULL;
    cyc_per_sec = (uint64_t)cpu_mhz * 1000000ULL;

    st->cyc_per_pkt = (frame_bits * cyc_per_sec) / rate_bps;
    if (st->cyc_per_pkt == 0u)
        st->cyc_per_pkt = 1u;

    st->start_cyc = now_cyc;
    st->next_tx_cyc = now_cyc;
    if (cfg->duration_ms)
        st->end_cyc = now_cyc + ((uint64_t)cfg->duration_ms * (uint64_t)cpu_mhz * 1000ULL);
    else
        st->end_cyc = 0u;

    st->active = 1u;
    return 0;
}

void npu_tr471_stop(struct npu_tr471_state *st)
{
    if (st)
        st->active = 0u;
}

uint32_t npu_tr471_tx_due(struct npu_tr471_state *st, uint64_t now_cyc,
                          uint32_t max_burst)
{
    uint32_t due = 0u;
    uint32_t frame_bytes;

    if (!st || !st->active || max_burst == 0u)
        return 0u;
    if (st->end_cyc && now_cyc >= st->end_cyc) {
        st->active = 0u;
        return 0u;
    }
    if ((st->cfg.flags & 1u) == 0u)
        return 0u;

    frame_bytes = st->cfg.payload_bytes + NPU_TR471_ETH_OVERHEAD;
    while (due < max_burst && now_cyc >= st->next_tx_cyc) {
        st->next_tx_cyc += st->cyc_per_pkt;
        st->tx_seq++;
        st->tx_pkts++;
        st->tx_bytes += frame_bytes;
        due++;
    }
    /* Re-anchor if severely behind to avoid unbounded catch-up bursts. */
    if (now_cyc > st->next_tx_cyc + (st->cyc_per_pkt * 64ULL))
        st->next_tx_cyc = now_cyc;
    return due;
}

void npu_tr471_rx_ingest(struct npu_tr471_state *st, uint32_t seq,
                         uint32_t payload_len, uint32_t tx_ts_us,
                         uint32_t rx_ts_us)
{
    int64_t raw_delay;
    uint32_t owdv;

    if (!st)
        return;

    st->rx_pkts++;
    st->rx_bytes += (uint64_t)payload_len + NPU_TR471_ETH_OVERHEAD;

    if (!st->rx_seen_any) {
        st->rx_seen_any = 1u;
        st->rx_expect_seq = seq + 1u;
    } else if (seq == st->rx_expect_seq) {
        st->rx_expect_seq = seq + 1u;
    } else if ((int32_t)(seq - st->rx_expect_seq) > 0) {
        st->rx_lost += (seq - st->rx_expect_seq);
        st->rx_expect_seq = seq + 1u;
    } else {
        st->rx_ooo++;
        if (st->rx_lost > 0u)
            st->rx_lost--;
    }

    raw_delay = (int64_t)(int32_t)(rx_ts_us - tx_ts_us);
    if (!st->base_delay_set || raw_delay < st->base_delay_us) {
        st->base_delay_us = raw_delay;
        st->base_delay_set = 1u;
    }
    owdv = (uint32_t)(raw_delay - st->base_delay_us);
    if (owdv < st->owdv_min_us)
        st->owdv_min_us = owdv;
    if (owdv > st->owdv_max_us)
        st->owdv_max_us = owdv;
    st->owdv_sum_us += owdv;
    st->owdv_samples++;
}

void npu_tr471_get_stats(const struct npu_tr471_state *st, uint64_t now_cyc,
                         uint32_t hart_id, struct airoha_npu_tr471_stats *out)
{
    uint64_t elapsed_cyc;
    uint64_t elapsed_us;

    if (!st || !out)
        return;

    tr471_zero(out, sizeof(*out));
    out->tx_pkts = st->tx_pkts;
    out->tx_bytes = st->tx_bytes;
    out->rx_pkts = st->rx_pkts;
    out->rx_bytes = st->rx_bytes;
    out->rx_lost = st->rx_lost;
    out->rx_ooo = st->rx_ooo;
    out->owdv_min_us = st->owdv_samples ? st->owdv_min_us : 0u;
    out->owdv_max_us = st->owdv_max_us;
    out->owdv_avg_us = st->owdv_samples ?
        (uint32_t)(st->owdv_sum_us / st->owdv_samples) : 0u;
    out->active = st->active;
    out->hart_id = hart_id;

    elapsed_cyc = (now_cyc > st->start_cyc) ? (now_cyc - st->start_cyc) : 0u;
    elapsed_us = st->cpu_mhz ? (elapsed_cyc / st->cpu_mhz) : 0u;
    if (elapsed_us > 0u) {
        uint64_t bytes = st->tx_bytes ? st->tx_bytes : st->rx_bytes;
        out->achieved_mbps = (uint32_t)((bytes * 8ULL) / elapsed_us);
    }
}
