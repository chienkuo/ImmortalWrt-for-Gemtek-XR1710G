/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room MT7996 (Eagle) TX & TXFREE v3 Engine:
 *  - Hart 2: Dual-track TX engine for Band 0/1 (512 descs) & Band 2 (1024 descs)
 *      1) Fast path: receives zero-copy frames from FE TDMA RX Ring 0/1,
 *         constructs 128B HW TXD+TXP in Main SRAM, writes 16B TXDMAD
 *         {txd_sram_phys, 0x40800000, 0, 0}, and kicks PCIe CPU_IDX.
 *      2) Slow path: drains SW TX queues populated by Hart 3 (HostADPT TX2/3),
 *         writes 16B TXDMAD {txd_dram_pa, 0x004c4000 | len, skb_pa, 0}.
 *  - Hart 4: TXFREE v3 token recycler on MT_RXQ_TXFREE_BAND0
 *      Unpacks 2 x 15-bit MSDU tokens per 32-bit word (skipping bits[31:30]
 *      info headers), frees NPU-owned tokens (< token_size) via
 *      mt7996_pool_free_tx(), forwards events to HostADPT so Linux mt76 can
 *      reclaim host-owned tokens (>= token_size), and refills the RXDMAD.
 */
#include "mt7996_wfo_hw.h"

/* Track RX buf_ids attached to TXFREE RX ring slots (up to 1024) */
static uint16_t g_txfree_buf_ids[1024];

void mt7996_tx_init_ring(uint32_t band, uint32_t size)
{
    uint32_t b = band ? 1u : 0u;
    uint32_t max_sz = b ? MT7996_WFO_TX_BAND2_DEPTH : MT7996_WFO_TX_BAND0_DEPTH;
    struct mt7996_wfdma_desc *ring = b ? wfo_tx_b2_ring() : wfo_tx_b0_ring();
    uint32_t i;

    if (size == 0u || size > max_sz)
        size = max_sz;
    if (b) {
        g_mt7996_wfo.tx_b2_size = size;
        g_mt7996_wfo.tx_b2_cpu_idx = 0u;
    } else {
        g_mt7996_wfo.tx_b0_size = size;
        g_mt7996_wfo.tx_b0_cpu_idx = 0u;
    }

    for (i = 0u; i < size; i++) {
        ring[i].buf0 = 0u;
        ring[i].ctrl = MT7996_TXDMAD_CTRL_DDONE; /* Pre-mark DDONE=1 */
        ring[i].buf1 = 0u;
        ring[i].info = 0u;
    }
    wfo_fence();
}

void mt7996_tx_init_fast_txd_pool(uint32_t band, uint32_t size)
{
    uint32_t b = band ? 1u : 0u;
    uint32_t max_sz = b ? MT7996_WFO_TX_BAND2_DEPTH : MT7996_WFO_TX_BAND0_DEPTH;
    struct mt7996_hw_txd_fast *pool = wfo_txd_fast_pool(b);
    uint32_t i;

    if (size == 0u || size > max_sz)
        size = max_sz;
    memset(pool, 0, sizeof(*pool) * size);
    for (i = 0u; i < size; i++) {
        pool[i].w[0] = 0x00100000u;
        pool[i].w[31] = 0x00010000u;
    }
    wfo_fence();
}

void mt7996_tx_kick_ring(uint32_t band)
{
    if (band == 0u) {
        if (g_mt7996_wfo.pcie_tx_b0_reg)
            wfo_hw_w32(g_mt7996_wfo.pcie_tx_b0_reg + 0x08u,
                       g_mt7996_wfo.tx_b0_cpu_idx);
    } else {
        if (g_mt7996_wfo.pcie_tx_b2_reg)
            wfo_hw_w32(g_mt7996_wfo.pcie_tx_b2_reg + 0x08u,
                       g_mt7996_wfo.tx_b2_cpu_idx);
    }
}

/*
 * Build 128B fast-path HW TXD+TXP in Main SRAM and enqueue 16B TXDMAD onto
 * MT7996 WFDMA TX Band 0 (512) or Band 2 (1024).
 */
int mt7996_tx_submit_fast(uint32_t band, uint32_t pkt_paddr, uint16_t pkt_len,
                          uint16_t token_id, uint32_t info0, uint32_t info2)
{
    uint32_t b = band ? 1u : 0u;
    struct mt7996_wfdma_desc *ring = b ? wfo_tx_b2_ring() : wfo_tx_b0_ring();
    struct mt7996_hw_txd_fast *pool = wfo_txd_fast_pool(b);
    uint32_t ring_sz = b ? g_mt7996_wfo.tx_b2_size : g_mt7996_wfo.tx_b0_size;
    uint16_t idx = b ? g_mt7996_wfo.tx_b2_cpu_idx : g_mt7996_wfo.tx_b0_cpu_idx;
    uint16_t next_idx;
    volatile struct mt7996_wfdma_desc *d;
    volatile struct mt7996_wfdma_desc *d_next;
    struct mt7996_hw_txd_fast *txd;
    uint32_t wcid, tid, bss_idx, am_flag;

    if (ring_sz == 0u)
        return -1;
    next_idx = (uint16_t)(idx + 1u);
    if (next_idx >= ring_sz)
        next_idx = 0u;

    d = &ring[idx];
    d_next = &ring[next_idx];
    /* Verify both current and next slots have DDONE=1 (matches 0x8400f28c/f34e) */
    if ((d->ctrl & MT7996_TXDMAD_CTRL_DDONE) == 0u ||
        (d_next->ctrl & MT7996_TXDMAD_CTRL_DDONE) == 0u)
        return -1;

    wcid = (info0 >> 14) & 0x7FFu;
    if (wcid == 0x7FFu)
        wcid = 0xFFFu;
    tid = (info0 >> 26) & 0xFu;
    bss_idx = (info2 >> 24) & 0x7Fu;
    am_flag = (info2 >> 31) & 1u;

    txd = &pool[idx];
    txd->w[0]  = 0x00100000u;
    txd->w[8]  = (((uint32_t)token_id) << 16) | 0x00000180u | (am_flag << 2);
    txd->w[9]  = 0x00210000u | (tid << 8) | bss_idx;
    txd->w[10] = (wcid << 16) | 8u;
    txd->w[12] = (pkt_paddr & 0x3FFFFFFFu) | 0x80000000u;
    txd->w[13] = (uint32_t)pkt_len & 0xFFFu;
    txd->w[31] = 0x00010000u;
    wfo_fence();

    d->buf0 = wfo_sram_phys(txd);
    d->buf1 = 0u;
    d->info = 0u;
    wfo_fence();
    d->ctrl = MT7996_TXDMAD_CTRL_FAST; /* 0x40800000: LS0=1, SDL0=128B, DDONE=0 */
    wfo_fence();

    if (b)
        g_mt7996_wfo.tx_b2_cpu_idx = next_idx;
    else
        g_mt7996_wfo.tx_b0_cpu_idx = next_idx;

    g_mt7996_wfo.stats.tx_fast_pkts++;
    return 0;
}

static int tx_drain_slow_queue(uint32_t band, uint32_t budget)
{
    uint32_t b = band ? 1u : 0u;
    struct wfo_slow_tx_item *q = wfo_slow_tx_queue(b);
    struct mt7996_wfdma_desc *ring = b ? wfo_tx_b2_ring() : wfo_tx_b0_ring();
    uint32_t ring_sz = b ? g_mt7996_wfo.tx_b2_size : g_mt7996_wfo.tx_b0_size;
    uint16_t qidx = g_mt7996_wfo.slow_tx_cons[b];
    uint32_t processed = 0u;

    if (ring_sz == 0u)
        return 0;

    while (processed < budget) {
        volatile struct wfo_slow_tx_item *item = &q[qidx];
        uint16_t tidx = b ? g_mt7996_wfo.tx_b2_cpu_idx : g_mt7996_wfo.tx_b0_cpu_idx;
        uint16_t tnext = (uint16_t)(tidx + 1u);
        volatile struct mt7996_wfdma_desc *d;
        uint32_t ctrl;

        if (item->valid == 0u)
            break;
        if (tnext >= ring_sz)
            tnext = 0u;
        d = &ring[tidx];
        if ((d->ctrl & MT7996_TXDMAD_CTRL_DDONE) == 0u)
            break;

        d->buf0 = (item->txd_paddr & 0x3FFFFFFFu) | 0x80000000u;
        d->buf1 = (item->skb_paddr & 0x3FFFFFFFu) | 0x80000000u;
        d->info = 0u;
        ctrl = MT7996_TXDMAD_CTRL_SLOW_BASE | ((uint32_t)item->skb_len & 0x3FFFu);
        wfo_fence();
        d->ctrl = ctrl; /* SDL0=76B, LS1=1, SDL1=skb_len, DDONE=0 */
        wfo_fence();

        item->valid = 0u;
        wfo_fence();

        if (b)
            g_mt7996_wfo.tx_b2_cpu_idx = tnext;
        else
            g_mt7996_wfo.tx_b0_cpu_idx = tnext;

        qidx = (uint16_t)((qidx + 1u) & (MT7996_WFO_SLOW_TX_DEPTH - 1u));
        g_mt7996_wfo.slow_tx_cons[b] = qidx;
        g_mt7996_wfo.stats.tx_slow_pkts++;
        processed++;
    }

    if (processed > 0u)
        mt7996_tx_kick_ring(b);

    return (processed > 0u) ? 1 : 0;
}

/*
 * Hart 2: Alternates draining HostADPT slow-path TX queues (Band 0/2) and
 * FE TDMA RX fast-path rings (Ring 0/1).
 */
int mt7996_tx_poll_hart2(uint32_t budget)
{
    int did = 0;

    if (!g_mt7996_wfo.tx_fast_active)
        return 0;

    if (tx_drain_slow_queue(0u, budget))
        did = 1;
    if (tx_drain_slow_queue(1u, budget))
        did = 1;
    if (mt7996_tdma_rx_poll(0u, budget))
        did = 1;
    if (mt7996_tdma_rx_poll(1u, budget))
        did = 1;
    return did;
}

int mt7996_txfree_init_ring(uint32_t size)
{
    struct mt7996_wfdma_desc *ring;
    uint32_t i;

    if (!g_mt7996_wfo.txfree_ring_pa || !g_mt7996_wfo.pkt_base_pa)
        return -1;
    if (size == 0u || size > 1024u)
        size = MT7996_WFO_TXFREE_DEF_DEPTH;
    g_mt7996_wfo.txfree_size = size;
    ring = (struct mt7996_wfdma_desc *)wfo_dram_uncached(g_mt7996_wfo.txfree_ring_pa);
    if (!ring)
        return -1;

    for (i = 0u; i < size; i++) {
        int buf_id = mt7996_pool_alloc_rx();
        uint32_t buf_pa;

        if (buf_id < 0)
            return -1;
        g_txfree_buf_ids[i] = (uint16_t)buf_id;
        buf_pa = (((g_mt7996_wfo.pkt_base_pa +
                    ((uint32_t)buf_id << MT7996_WFO_PKT_STRIDE_SHIFT)) &
                   0x3FFFFFFFu) | 0x80000000u) + MT7996_WFO_RX_HEADROOM;
        ring[i].buf0 = buf_pa;
        ring[i].buf1 = ((uint32_t)buf_id) << 16;
        ring[i].info = 0u;
        wfo_fence();
        ring[i].ctrl = MT7996_RXDMAD_CTRL_RRO; /* 0x07000100 */
    }
    g_mt7996_wfo.txfree_idx = 0u;
    g_mt7996_wfo.txfree_batch = 0u;
    wfo_fence();
    return 0;
}

/*
 * Hart 4: Poll MT_RXQ_TXFREE_BAND0, unpack 2 x 15-bit MSDU Token IDs from
 * TXFREE v3 packets (pkt_type == 6 or 24), recycle NPU tokens < token_size,
 * forward event packet to HostADPT RX0 for Linux mt76 host-token accounting,
 * and refill the RXDMAD slot.
 */
int mt7996_txfree_poll_hart4(uint32_t budget)
{
    struct mt7996_wfdma_desc *ring;
    uint32_t ring_sz = g_mt7996_wfo.txfree_size;
    uint16_t idx = g_mt7996_wfo.txfree_idx;
    uint8_t batch = g_mt7996_wfo.txfree_batch;
    uint32_t processed = 0u;

    if (!g_mt7996_wfo.txdone_active || !g_mt7996_wfo.txfree_ring_pa ||
        !g_mt7996_wfo.pkt_base_pa || ring_sz == 0u)
        return 0;

    ring = (struct mt7996_wfdma_desc *)wfo_dram_uncached(g_mt7996_wfo.txfree_ring_pa);
    if (!ring)
        return 0;

    while (processed < budget) {
        volatile struct mt7996_wfdma_desc *d = &ring[idx];
        uint32_t ctrl = d->ctrl;
        uint16_t cur_buf_id;
        int new_buf_id;
        uint32_t pkt_pa, hdr_pa;
        uint32_t *words;
        uint32_t *hdr_u;
        uint32_t w0, pkt_type;
        uint16_t sdl0;

        if ((ctrl & MT7996_TXDMAD_CTRL_DDONE) == 0u)
            break;

        new_buf_id = mt7996_pool_alloc_rx();
        if (new_buf_id < 0)
            break;

        cur_buf_id = g_txfree_buf_ids[idx];
        sdl0 = (uint16_t)((ctrl >> 16) & 0x3FFFu);
        hdr_pa = g_mt7996_wfo.pkt_base_pa +
                 ((uint32_t)cur_buf_id << MT7996_WFO_PKT_STRIDE_SHIFT);
        pkt_pa = hdr_pa + MT7996_WFO_RX_HEADROOM;
        words = (uint32_t *)wfo_dram_cached(pkt_pa);

        if (words) {
            wfo_dcache_inv_range(words, sdl0 ? sdl0 : 64u);
            w0 = words[0];
            pkt_type = w0 >> 27;

            if (pkt_type == 6u || pkt_type == 24u) {
                /* TXFREE v3 event: byte_cnt=w0[15:0], msdu_cnt=w0[23:16], words at +12 */
                uint32_t byte_cnt = w0 & 0xFFFFu;
                uint32_t msdu_cnt = (w0 >> 16) & 0xFFu;
                uint32_t rem = (byte_cnt > 12u) ? (byte_cnt - 12u) : 0u;
                uint32_t done_cnt = 0u;
                uint32_t wi = 0u;

                while (done_cnt < msdu_cnt && rem >= 4u) {
                    uint32_t tw = words[3u + wi];

                    wi++;
                    rem -= 4u;
                    /* Skip INFO/PAIR header words where bit 31 or bit 30 is set */
                    if ((tw & 0xC0000000u) != 0u)
                        continue;

                    {
                        uint16_t tok0 = (uint16_t)(tw & 0x7FFFu);
                        uint16_t tok1 = (uint16_t)((tw >> 15) & 0x7FFFu);

                        if (tok0 != 0x7FFFu) {
                            done_cnt++;
                            if (tok0 < g_mt7996_wfo.token_size) {
                                mt7996_pool_free_tx(tok0);
                                g_mt7996_wfo.stats.txfree_tokens++;
                            }
                        }
                        if (done_cnt < msdu_cnt && tok1 != 0x7FFFu) {
                            done_cnt++;
                            if (tok1 < g_mt7996_wfo.token_size) {
                                mt7996_pool_free_tx(tok1);
                                g_mt7996_wfo.stats.txfree_tokens++;
                            }
                        }
                    }
                }
                g_mt7996_wfo.stats.txfree_events++;
            } else {
                g_mt7996_wfo.stats.txfree_non_txfree++;
            }
        }

        /* Forward TXFREE / MCU event to HostADPT RX0 for host-token / WA handling */
        hdr_u = (uint32_t *)wfo_dram_uncached(hdr_pa);
        if (hdr_u)
            hdr_u[0] = 0x08000000u | (((uint32_t)sdl0 & 0x3FFFu) << 3);

        if (mt7996_slow_rx_push(0u, (int32_t)cur_buf_id, sdl0, sdl0,
                                0u, 0u, 0u, 2u) != 0)
            mt7996_pool_free_rx(cur_buf_id);

        /* Refill TXFREE RXDMAD with new RX buffer */
        g_txfree_buf_ids[idx] = (uint16_t)new_buf_id;
        d->buf0 = (((g_mt7996_wfo.pkt_base_pa +
                     ((uint32_t)new_buf_id << MT7996_WFO_PKT_STRIDE_SHIFT)) &
                    0x3FFFFFFFu) | 0x80000000u) + MT7996_WFO_RX_HEADROOM;
        d->buf1 = ((uint32_t)new_buf_id) << 16;
        d->info = 0u;
        wfo_fence();
        d->ctrl = MT7996_RXDMAD_CTRL_RRO; /* 0x07000100 */
        wfo_fence();

        {
            uint16_t kick_slot = idx;

            idx++;
            if (idx >= ring_sz)
                idx = 0u;
            batch++;
            if (batch >= 16u && g_mt7996_wfo.pcie_txfree_reg) {
                wfo_hw_w32(g_mt7996_wfo.pcie_txfree_reg + 0x08u, kick_slot);
                batch = 0u;
            }
        }
        processed++;
    }

    if (batch > 0u && processed > 0u && g_mt7996_wfo.pcie_txfree_reg) {
        uint16_t prev = (idx == 0u) ? (uint16_t)(ring_sz - 1u)
                                    : (uint16_t)(idx - 1u);
        wfo_hw_w32(g_mt7996_wfo.pcie_txfree_reg + 0x08u, prev);
        batch = 0u;
    }

    g_mt7996_wfo.txfree_idx = idx;
    g_mt7996_wfo.txfree_batch = batch;
    return (processed > 0u) ? 1 : 0;
}
