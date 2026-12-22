/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room EN7581 Frame Engine TDMA (0x1fb50800 TX / 0x1fb50900 RX) and
 * Hardware TX-Done Completion FIFO (0x1fb50fdc..0x1fb50fe8) engine.
 *
 * - Uplink (Wi-Fi RX -> PPE1/PPE2 -> 10G LAN/PON):
 *     Hart 5 submits 802.3 frames into TDMA TX Ring 0 (2048 x 32B).
 *     PPE hit  -> FE transmits at line rate, pushes (buf_id, bit16=1) to
 *                 0x1fb50fe0 -> Hart 0 fast-frees rx buf_id.
 *     PPE miss -> FE pushes (buf_id, bit16=0) to 0x1fb50fe0 + (foe_entry, crsn)
 *                 to 0x1fb50fdc -> Hart 0 routes to Hart 3 slow-path RX queue
 *                 so Linux mt76_npu_check_ppe() binds the flow!
 *
 * - Downlink (10G LAN/PON -> PPE1/PPE2 WDMA bind -> Wi-Fi TX):
 *     TDMA RX Rings 0 & 1 (2 x 1024 x 32B) hold pre-allocated 2 KiB buffers
 *     from tx-pkt. Hart 2 extracts zero-copy token_id = (paddr - base) >> 11
 *     and PPE WDMA metadata (wcid, band, tid, bss_idx, am_flag), immediately
 *     refills the slot, and submits a 128B HW TXD+TXP to MT7996 WFDMA.
 */
#include "mt7996_wfo_hw.h"

#define TDMA_TX_RING_BASE(r)    ((uint32_t)AIROHA_FE_TDMA_TX_BASE + ((r) << 4))
#define TDMA_RX_RING_BASE(r)    ((uint32_t)AIROHA_FE_TDMA_RX_BASE + ((r) << 4))

int mt7996_tdma_init_tx(void)
{
    struct fe_tdma_desc *ring;
    uint32_t ring_pa;
    uint32_t v;
    uint32_t i;

    if (!g_mt7996_wfo.sram_ready)
        return -1;
    ring = wfo_tdma_tx0_ring();
    memset(ring, 0, sizeof(*ring) * MT7996_WFO_TDMA_TX0_DEPTH);
    for (i = 0u; i < MT7996_WFO_TDMA_TX0_DEPTH; i++) {
        ring[i].w1 = FE_TDMA_DDONE_BIT;
        ring[i].info1 = FE_TDMA_TX_INFO1_PPE;
    }
    wfo_fence();

    ring_pa = wfo_sram_phys(ring);
    wfo_hw_w32(TDMA_TX_RING_BASE(0u) + 0x00u, ring_pa);
    wfo_hw_w32(TDMA_TX_RING_BASE(0u) + 0x04u, MT7996_WFO_TDMA_TX0_DEPTH);
    wfo_hw_w32(TDMA_TX_RING_BASE(0u) + 0x08u, 0u);
    g_mt7996_wfo.tdma_tx0_cpu_idx = 0u;

    /* Interrupt coalescing and TX0 done enable */
    wfo_hw_w32((uint32_t)AIROHA_FE_TDMA_DELAY_INT, 0x01010101u);
    wfo_hw_w32((uint32_t)AIROHA_FE_TDMA_INT_MASK, 0x00000001u);

    /* Enable TDMA TX DMA + burst configuration */
    v = wfo_hw_r32((uint32_t)AIROHA_FE_TDMA_GLB_CFG);
    v |= 0x00000071u; /* bit0=TX_EN, bits[5:4]=burst, bit6=WB_DDONE */
    wfo_hw_w32((uint32_t)AIROHA_FE_TDMA_GLB_CFG, v);

    /* Enable CDM4 -> TDMA Hardware TX-Done FIFO (0x1fb50fdc..0x1fb50fe8) */
    wfo_hw_w32((uint32_t)AIROHA_FE_CDM4_TXDONE_EN, 3u);
    wfo_hw_w32((uint32_t)AIROHA_FE_CDM4_TXDONE_ROUTE, 0x80048004u);
    v = wfo_hw_r32((uint32_t)AIROHA_FE_TDMA_TXDONE_CFG);
    v = (v & 0xFFF300FFu) | 0x00190100u;
    wfo_hw_w32((uint32_t)AIROHA_FE_TDMA_TXDONE_CFG, v);

    wfo_fence();
    return 0;
}

int mt7996_tdma_init_rx(void)
{
    uint32_t r, i;
    uint32_t v;

    if (!g_mt7996_wfo.sram_ready || !g_mt7996_wfo.tx_pkt_base_pa)
        return -1;

    /* Enable FE/QDMA0 WDMA -> TDMA RX path (bit 31) */
    v = wfo_hw_r32((uint32_t)AIROHA_QDMA0_WDMA_RX_EN);
    wfo_hw_w32((uint32_t)AIROHA_QDMA0_WDMA_RX_EN, v | 0x80000000u);

    for (r = 0u; r < 2u; r++) {
        struct fe_tdma_desc *ring = wfo_tdma_rx_ring(r);
        uint32_t base_reg = TDMA_RX_RING_BASE(r);
        uint32_t ring_pa = wfo_sram_phys(ring);

        memset(ring, 0, sizeof(*ring) * MT7996_WFO_TDMA_RX_DEPTH);
        wfo_hw_w32(base_reg + 0x00u, ring_pa);
        v = wfo_hw_r32(base_reg + 0x04u);
        v = (v & 0xFFFFE000u) | MT7996_WFO_TDMA_RX_DEPTH;
        wfo_hw_w32(base_reg + 0x04u, v);

        for (i = 0u; i < MT7996_WFO_TDMA_RX_DEPTH; i++) {
            int tx_id = mt7996_pool_alloc_tx();
            uint32_t buf_pa;

            if (tx_id < 0)
                return -1;
            buf_pa = ((g_mt7996_wfo.tx_pkt_base_pa +
                       ((uint32_t)tx_id << MT7996_WFO_PKT_STRIDE_SHIFT)) &
                      0x3FFFFFFFu) | 0x80000000u;
            ring[i].pkt_paddr = buf_pa;
            ring[i].w1 = FE_TDMA_RX_BUF_LEN; /* DDONE = 0, len = 2048 */
        }
        wfo_fence();
        wfo_hw_w32(base_reg + 0x08u, MT7996_WFO_TDMA_RX_DEPTH - 1u);
        wfo_hw_w32(base_reg + 0x0Cu, 0u);
        g_mt7996_wfo.tdma_rx_idx[r] = 0u;
    }

    /* Enable TDMA RX DMA (bit 2) */
    v = wfo_hw_r32((uint32_t)AIROHA_FE_TDMA_GLB_CFG);
    wfo_hw_w32((uint32_t)AIROHA_FE_TDMA_GLB_CFG, v | 0x00000004u);
    g_mt7996_wfo.tdma_initialized = 1u;
    wfo_fence();
    return 0;
}

int mt7996_tdma_tx_enqueue(uint16_t buf_id, uint32_t eth_paddr, uint16_t eth_len)
{
    uint16_t idx = g_mt7996_wfo.tdma_tx0_cpu_idx;
    volatile struct fe_tdma_desc *d = &wfo_tdma_tx0_ring()[idx];
    uint32_t pad_len = (eth_len >= 60u) ? (uint32_t)eth_len : 60u;
    uint16_t next_idx;

    /* Descriptor must have been completed by HW (DDONE == 1) before reuse */
    if ((d->w1 & FE_TDMA_DDONE_BIT) == 0u)
        return -1;

    d->pkt_paddr = (eth_paddr & 0x3FFFFFFFu) | 0x80000000u;
    d->info0 = 0x80000000u | ((uint32_t)buf_id << 14);
    d->info1 = FE_TDMA_TX_INFO1_PPE;
    wfo_fence();
    /* Clear DDONE (bit 31 = 0) and set length last as HW handoff */
    d->w1 = pad_len & 0xFFFFu;
    wfo_fence();

    next_idx = (uint16_t)((idx + 1u) & (MT7996_WFO_TDMA_TX0_DEPTH - 1u));
    g_mt7996_wfo.tdma_tx0_cpu_idx = next_idx;
    wfo_hw_w32(TDMA_TX_RING_BASE(0u) + 0x08u, next_idx);
    g_mt7996_wfo.stats.tdma_tx_enq++;
    return 0;
}

/*
 * Drain Hardware TDMA TX-Done Completion FIFO (0x1fb50fdc..0x1fb50fe4).
 * Runs on Hart 0 every loop tick (equivalent to PLIC IRQ 95 handler).
 */
int mt7996_tdma_txdone_drain(uint32_t budget)
{
    uint32_t cnt;
    uint32_t done = 0u;

    if (!g_mt7996_wfo.tdma_initialized)
        return 0;

    cnt = wfo_hw_r32((uint32_t)AIROHA_FE_TDMA_TXDONE_CNT) & 0xFFFFu;
    if (cnt == 0u)
        return 0;
    if (cnt > budget)
        cnt = budget;

    while (done < cnt) {
        uint32_t entry = wfo_hw_r32((uint32_t)AIROHA_FE_TDMA_TXDONE_FIFO);
        uint16_t buf_id;

        if ((entry & 0x80000000u) != 0u) /* bit 31 == 1 -> FIFO empty */
            break;

        buf_id = (uint16_t)(entry & 0xFFFFu);
        if ((entry & (1u << 16)) != 0u) {
            /* PPE hit: line-rate forwarded by FE -> fast-free RX buf_id */
            mt7996_pool_free_rx(buf_id);
            g_mt7996_wfo.stats.tdma_tx_fast_free++;
        } else {
            /* PPE miss / exception: read (foe_entry, crsn) & route to HostADPT */
            uint32_t info = wfo_hw_r32((uint32_t)AIROHA_FE_TDMA_TXDONE_INFO);
            uint16_t foe_entry = (uint16_t)(info & 0xFFFFu);
            uint8_t crsn = (uint8_t)((info >> 16) & 0x1Fu);
            uint32_t hdr_pa = g_mt7996_wfo.pkt_base_pa +
                              ((uint32_t)buf_id << MT7996_WFO_PKT_STRIDE_SHIFT);
            uint32_t *hdr = (uint32_t *)wfo_dram_uncached(hdr_pa);
            uint16_t pkt_len = 0u;
            uint32_t band = 0u;

            if (hdr) {
                uint32_t meta = hdr[0];

                pkt_len = (uint16_t)((meta >> 3) & 0x3FFFu);
                band = meta & 1u;
            }
            if (pkt_len == 0u ||
                mt7996_slow_rx_push(band, (int32_t)buf_id, pkt_len, pkt_len,
                                    foe_entry, crsn, 1u, 2u) != 0) {
                mt7996_pool_free_rx(buf_id);
            }
            g_mt7996_wfo.stats.tdma_tx_ppe_miss++;
        }

        /* Pop entry from hardware FIFO (bit 30 = 1) */
        wfo_hw_w32((uint32_t)AIROHA_FE_TDMA_TXDONE_FIFO, 0x40000000u);
        done++;
    }
    return (done > 0u) ? 1 : 0;
}

/*
 * Poll FE TDMA RX Ring 0 (Band 0/1) or Ring 1 (Band 2) on Hart 2.
 * Zero-copy: TDMA RX buffer index in tx-pkt IS the MT7996 TX token_id!
 */
int mt7996_tdma_rx_poll(uint32_t ring_idx, uint32_t budget)
{
    uint32_t r = ring_idx ? 1u : 0u;
    struct fe_tdma_desc *ring = wfo_tdma_rx_ring(r);
    uint32_t base_reg = TDMA_RX_RING_BASE(r);
    uint16_t idx = g_mt7996_wfo.tdma_rx_idx[r];
    uint32_t processed = 0u;
    uint32_t batch = 0u;
    uint32_t submitted = 0u;
    uint32_t last_band = r;

    if (!g_mt7996_wfo.tdma_initialized)
        return 0;

    while (processed < budget) {
        volatile struct fe_tdma_desc *d = &ring[idx];
        uint32_t w1 = d->w1;
        uint32_t pkt_pa, info0, info2;
        uint16_t pkt_len, token_id;
        uint32_t band;
        int new_tx_id;

        if ((w1 & FE_TDMA_DDONE_BIT) == 0u)
            break;

        pkt_pa = d->pkt_paddr;
        pkt_len = (uint16_t)(w1 & 0xFFFFu);
        info0 = d->info0;
        info2 = d->info2;
        band = (info0 >> 25) & 1u;
        last_band = band;

        token_id = (uint16_t)(((pkt_pa & 0x3FFFFFFFu) -
                               (g_mt7996_wfo.tx_pkt_base_pa & 0x3FFFFFFFu)) >>
                              MT7996_WFO_PKT_STRIDE_SHIFT);

        new_tx_id = mt7996_pool_alloc_tx();
        if (new_tx_id < 0) {
            /* No replacement buffer: recycle current slot directly back to HW */
            d->w1 = FE_TDMA_RX_BUF_LEN;
            wfo_fence();
            batch++;
            processed++;
            idx = (uint16_t)((idx + 1u) & (MT7996_WFO_TDMA_RX_DEPTH - 1u));
            break;
        }

        /* Refill TDMA RX slot immediately with fresh tx-pkt buffer */
        d->pkt_paddr = ((g_mt7996_wfo.tx_pkt_base_pa +
                         ((uint32_t)new_tx_id << MT7996_WFO_PKT_STRIDE_SHIFT)) &
                        0x3FFFFFFFu) | 0x80000000u;
        wfo_fence();
        d->w1 = FE_TDMA_RX_BUF_LEN;
        wfo_fence();

        if (mt7996_tx_submit_fast(band, pkt_pa, pkt_len, token_id,
                                  info0, info2) == 0) {
            submitted++;
            g_mt7996_wfo.stats.tdma_rx_pkts++;
        } else {
            mt7996_pool_free_tx(token_id);
        }

        batch++;
        processed++;
        if (batch >= 8u) {
            wfo_hw_w32(base_reg + 0x08u, idx);
            if (submitted > 0u) {
                mt7996_tx_kick_ring(last_band);
                submitted = 0u;
            }
            batch = 0u;
        }
        idx = (uint16_t)((idx + 1u) & (MT7996_WFO_TDMA_RX_DEPTH - 1u));
    }

    if (batch > 0u) {
        uint16_t kick_idx = (idx == 0u) ? (uint16_t)(MT7996_WFO_TDMA_RX_DEPTH - 1u)
                                        : (uint16_t)(idx - 1u);
        wfo_hw_w32(base_reg + 0x08u, kick_idx);
        if (submitted > 0u)
            mt7996_tx_kick_ring(last_band);
    }

    g_mt7996_wfo.tdma_rx_idx[r] = idx;
    return (processed > 0u) ? 1 : 0;
}
