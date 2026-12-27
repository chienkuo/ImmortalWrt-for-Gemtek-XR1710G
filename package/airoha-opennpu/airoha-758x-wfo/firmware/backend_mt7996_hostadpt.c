/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room HostADPT (0x1ec0d000) Hart 3 Slow-Path Bidirectional Engine:
 *  - TX2 (+0x0a0, Band 0/1) & TX3 (+0x0b0, Band 2): 208B descriptors from
 *    Linux mt76_npu_dma_add_buf() -> GDMA ch0 76B txwi copy into npu_txd_addr
 *    -> push onto Hart 2 slow-path SW TX queue -> kick TX_DMA_IDX.
 *  - RX0 (+0x180, Band 0/1) & RX1 (+0x190, Band 2): drain slow-path RX queues
 *    -> GDMA ch3 copy min(len, 1792) bytes into Linux page_pool buffer -> pack
 *    24B descriptor with (foe_entry, crsn, ppe_valid, hdr_w0, DONE=1) -> free
 *    rx buf_id -> advance RX_DMA_IDX to trigger ARM64 mt76-npu IRQ.
 */
#include "mt7996_wfo_hw.h"

static uint32_t hadpt_read_u32_le(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void mt7996_hostadpt_refresh_rings(void)
{
    uint32_t base = (uint32_t)AIROHA_NPU_HOSTADPT_BASE;

    if (g_mt7996_wfo.hadpt_reinit_tx || g_mt7996_wfo.hadpt_tx_pa[0] == 0u) {
        uint32_t tx2 = wfo_hw_r32(base + WFO_HADPT_TX2_BASE);
        uint32_t tx3 = wfo_hw_r32(base + WFO_HADPT_TX3_BASE);

        if (tx2 != 0u) {
            g_mt7996_wfo.hadpt_tx_pa[0] = tx2;
            g_mt7996_wfo.hadpt_tx_cnt[0] = wfo_hw_r32(base + WFO_HADPT_TX2_CNT);
            /* Host queue sync resumes at TX_DMA_IDX: adopt it, not 0. */
            g_mt7996_wfo.hadpt_tx_idx[0] = wfo_hw_r32(base + WFO_HADPT_TX2_DMA);
        }
        if (tx3 != 0u) {
            g_mt7996_wfo.hadpt_tx_pa[1] = tx3;
            g_mt7996_wfo.hadpt_tx_cnt[1] = wfo_hw_r32(base + WFO_HADPT_TX3_CNT);
            g_mt7996_wfo.hadpt_tx_idx[1] = wfo_hw_r32(base + WFO_HADPT_TX3_DMA);
        }
        if (tx2 != 0u || tx3 != 0u)
            g_mt7996_wfo.hadpt_reinit_tx = 0u;
    }

    /*
     * A queue re-arm writes a fresh desc_base while our cache still holds a
     * non-zero stale ring: detect the base change per band and resync.
     */
    {
        uint32_t t;

        t = wfo_hw_r32(base + WFO_HADPT_TX2_BASE);
        if (t != 0u && t != g_mt7996_wfo.hadpt_tx_pa[0u] &&
            g_mt7996_wfo.hadpt_tx_pa[0u] != 0u) {
            g_mt7996_wfo.hadpt_tx_pa[0u] = t;
            g_mt7996_wfo.hadpt_tx_cnt[0u] = wfo_hw_r32(base + WFO_HADPT_TX2_CNT);
            g_mt7996_wfo.hadpt_tx_idx[0u] = wfo_hw_r32(base + WFO_HADPT_TX2_DMA);
        }
        t = wfo_hw_r32(base + WFO_HADPT_TX3_BASE);
        if (t != 0u && t != g_mt7996_wfo.hadpt_tx_pa[1u] &&
            g_mt7996_wfo.hadpt_tx_pa[1u] != 0u) {
            g_mt7996_wfo.hadpt_tx_pa[1u] = t;
            g_mt7996_wfo.hadpt_tx_cnt[1u] = wfo_hw_r32(base + WFO_HADPT_TX3_CNT);
            g_mt7996_wfo.hadpt_tx_idx[1u] = wfo_hw_r32(base + WFO_HADPT_TX3_DMA);
        }
    }

    if (g_mt7996_wfo.hadpt_reinit_rx || g_mt7996_wfo.hadpt_rx_pa[0] == 0u) {
        uint32_t rx0 = wfo_hw_r32(base + WFO_HADPT_RX0_BASE);
        uint32_t rx1 = wfo_hw_r32(base + WFO_HADPT_RX1_BASE);

        if (rx0 != 0u) {
            uint32_t c0 = wfo_hw_r32(base + WFO_HADPT_RX0_CNT);
            g_mt7996_wfo.hadpt_rx_pa[0] = rx0;
            g_mt7996_wfo.hadpt_rx_cnt[0] = c0 ? c0 : MT7996_WFO_HOSTADPT_RX_DEPTH;
        }
        if (rx1 != 0u) {
            uint32_t c1 = wfo_hw_r32(base + WFO_HADPT_RX1_CNT);
            g_mt7996_wfo.hadpt_rx_pa[1] = rx1;
            g_mt7996_wfo.hadpt_rx_cnt[1] = c1 ? c1 : MT7996_WFO_HOSTADPT_RX_DEPTH;
        }
        if (rx0 != 0u || rx1 != 0u)
            g_mt7996_wfo.hadpt_reinit_rx = 0u;
    }
}

/*
 * Poll HostADPT TX2 (band=0) or TX3 (band=1) 208-byte descriptors.
 */
int mt7996_hostadpt_poll_tx(uint32_t band, uint32_t budget)
{
    uint32_t b = band ? 1u : 0u;
    uint32_t base = (uint32_t)AIROHA_NPU_HOSTADPT_BASE;
    uint32_t ring_pa;
    uint32_t ring_cnt;
    uint32_t dma_reg = b ? (base + WFO_HADPT_TX3_DMA) : (base + WFO_HADPT_TX2_DMA);
    uint32_t cpu_reg = b ? (base + WFO_HADPT_TX3_CPU) : (base + WFO_HADPT_TX2_CPU);
    uint32_t txd_base = b ? g_mt7996_wfo.txd_dram_b2_pa : g_mt7996_wfo.txd_dram_b0_pa;
    uint32_t txd_mask = 0x1FFu;
    uint32_t idx;
    uint32_t processed = 0u;

    if (g_mt7996_wfo.hadpt_reinit_tx || !g_mt7996_wfo.hadpt_tx_pa[b])
        mt7996_hostadpt_refresh_rings();
    ring_pa = g_mt7996_wfo.hadpt_tx_pa[b];
    ring_cnt = g_mt7996_wfo.hadpt_tx_cnt[b];
    if (!ring_pa || !ring_cnt)
        return 0;
    if (!txd_base) {
        /*
         * The mt76 host never sends WLAN_SET_TX_BUF_SPACE_HW_BASE, so the
         * TXWI landing pool base can legitimately be zero: fall back to our
         * own L2-SRAM slow pool (silicon gap that wedged r14/r15: without a
         * pool poll_tx returned 0 and the WM command channel starved).
         */
        txd_base = wfo_txd_slow_pool_pa(b);
        if (!txd_base)
            return 0;
        /* 256B stride x 256 slots = 64KiB... our pool is 32KiB: 128B slots. */
        txd_mask = 0xFFu;
    }

    idx = g_mt7996_wfo.hadpt_tx_idx[b];
    if (idx >= ring_cnt)
        idx = 0u;

    /*
     * Program the WED slow-path delivery table once per ring base (blob
     * bring-up behaviour, silicon-verified): until c030 points at the TX2
     * ring, WM never delivers a single slow-path frame here.
     */
    if (b == 0u) {
        static uint32_t wed_prog_base;

        if (wed_prog_base != ring_pa) {
            uint32_t wed = (uint32_t)AIROHA_NPU_WED_BASE;

            wfo_hw_w32(wed + WFO_WED_GATE, 0x100u);
            wfo_hw_w32(wed + WFO_WED_TX2_QBASE, ring_pa);
            wfo_hw_w32(wed + WFO_WED_TX2_QCNT, (ring_cnt << 1) | 0x0Au);
            wfo_hw_w32(wed + WFO_WED_TX2_QCFG, (ring_cnt << 9) | 7u);
            wfo_hw_w32(wed + WFO_WED_ALLPASS_MASK, 0xFFFFFFFFu);
            wfo_fence();
            wed_prog_base = ring_pa;
        }
    }

    while (processed < budget) {
        uint32_t desc_pa = ring_pa + (idx * sizeof(struct wfo_hostadpt_tx_desc));
        volatile struct wfo_hostadpt_tx_desc *d =
            (volatile struct wfo_hostadpt_tx_desc *)wfo_dram_uncached(desc_pa);
        uint32_t ctrl;
        uint32_t skb_pa;
        uint16_t skb_len;
        uint32_t txd_slot_pa;
        uint16_t token_id = 0u;

        if (!d)
            break;
        ctrl = d->ctrl;
        /*
         * Slow-path TX protocol (host mt76 source + silicon-observed stock
         * blob): mt76_npu_dma_add_buf() writes the 208B descriptor and
         * raises ctrl bit0 (READY) -- it writes NO doorbell register and
         * never touches TX_CPU_IDX, so the descriptor bit is the only
         * publication edge.  The consumer clears bit0 (host reclaim sees
         * queue_available()), echoes its cursor into TX_DMA_IDX (what
         * mt76_dma_read_dma_idx()/queue sync reads back) and mirrors it
         * into TX_CPU_IDX the way the stock blob does (413/413 under load).
         */
        if ((ctrl & 1u) == 0u)
            break;

        skb_pa = d->pkt_paddr;
        skb_len = (uint16_t)((ctrl >> 18) & 0x1FFFu);
        if (skb_len == 0u)
            skb_len = (uint16_t)((ctrl >> 1) & 0x3FFFu);
        if (skb_len > 2048u)
            skb_len = 2048u;

        /* TXWI slot: 256B stride on a host pool, 128B on our fallback pool */
        txd_slot_pa = txd_base + ((idx & txd_mask) << (txd_mask == 0xFFu ? 7 : 8));

        /* Hardware GDMA copy of 76-byte MT7996 TXWI (desc + 16 -> txd_slot_pa) */
        wfo_gdma_copy(MT7996_GDMA_CH_TX_SLOW,
                      ((desc_pa + 16u) & 0x3FFFFFFFu) | 0x80000000u,
                      (txd_slot_pa & 0x3FFFFFFFu) | 0x80000000u,
                      MT7996_WFO_TXWI_COPY_LEN);

        /* Extract token_id at TXWI byte offset 34 (word 8 upper halfword) */
        {
            const volatile uint8_t *txd_u =
                (const volatile uint8_t *)wfo_dram_uncached(txd_slot_pa);
            if (txd_u)
                token_id = (uint16_t)txd_u[34] | ((uint16_t)txd_u[35] << 8);
        }

        if (mt7996_slow_tx_push(b, txd_slot_pa, skb_pa, skb_len, token_id) != 0)
            break;

        /* Clear DONE bit and advance TX_DMA_IDX */
        d->ctrl = ctrl & ~1u;
        wfo_fence();

        idx++;
        if (idx >= ring_cnt)
            idx = 0u;
        g_mt7996_wfo.hadpt_tx_idx[b] = idx;
        wfo_hw_w32(dma_reg, idx);
        wfo_hw_w32(cpu_reg, idx);
        g_mt7996_wfo.stats.hostadpt_tx_pkts++;
        processed++;
    }
    return (processed > 0u) ? 1 : 0;
}

/*
 * Write one 24-byte HostADPT RX descriptor (matching 0x8400f528 bit-for-bit)
 * and copy the packet payload via GDMA ch 3 into the Linux page_pool buffer.
 */
static int hadpt_submit_rx_one(uint32_t band, uint32_t src_pa, uint16_t pkt_len,
                               uint16_t cur_len, uint16_t foe_entry, uint8_t crsn,
                               uint8_t ppe_valid, uint8_t src_port, uint32_t hdr_w0)
{
    uint32_t b = band ? 1u : 0u;
    uint32_t base = (uint32_t)AIROHA_NPU_HOSTADPT_BASE;
    uint32_t dma_reg = b ? (base + WFO_HADPT_RX1_DMA) : (base + WFO_HADPT_RX0_DMA);
    uint32_t ring_pa = g_mt7996_wfo.hadpt_rx_pa[b];
    uint32_t ring_cnt = g_mt7996_wfo.hadpt_rx_cnt[b];
    uint32_t dma_idx, check_idx, next_idx;
    volatile struct wfo_hostadpt_rx_desc *check_d;
    volatile struct wfo_hostadpt_rx_desc *d;
    uint32_t dst_pa;
    uint32_t copy_len;
    uint32_t w0, w1;

    if (!ring_pa || ring_cnt < 4u)
        return -1;

    dma_idx = wfo_hw_r32(dma_reg);
    if (dma_idx >= ring_cnt)
        dma_idx = 0u;

    /* Reserve 2-slot margin so we never overwrite an unconsumed host descriptor */
    check_idx = dma_idx + 2u;
    if (check_idx >= ring_cnt)
        check_idx -= ring_cnt;

    check_d = (volatile struct wfo_hostadpt_rx_desc *)
        wfo_dram_uncached(ring_pa + (check_idx * sizeof(struct wfo_hostadpt_rx_desc)));
    if (!check_d || (check_d->ctrl & 1u) != 0u) {
        /* Ring full: nudge DMA_IDX to re-arm host NAPI if stalled */
        uint32_t prev = (dma_idx == 0u) ? (ring_cnt - 1u) : (dma_idx - 1u);
        wfo_hw_w32(dma_reg, prev);
        wfo_hw_w32(dma_reg, dma_idx);
        return -1;
    }

    d = (volatile struct wfo_hostadpt_rx_desc *)
        wfo_dram_uncached(ring_pa + (dma_idx * sizeof(struct wfo_hostadpt_rx_desc)));
    if (!d)
        return -1;

    dst_pa = hadpt_read_u32_le((const volatile uint8_t *)d + 12u);
    copy_len = (pkt_len <= MT7996_WFO_HOSTADPT_TX_COPY_MAX)
                   ? (uint32_t)pkt_len
                   : ((cur_len <= MT7996_WFO_HOSTADPT_TX_COPY_MAX)
                          ? (uint32_t)cur_len
                          : MT7996_WFO_HOSTADPT_TX_COPY_MAX);

    if (copy_len > 0u && dst_pa != 0u) {
        wfo_gdma_copy(MT7996_GDMA_CH_RX_HOSTADPT,
                      (src_pa & 0x3FFFFFFFu) | 0x80000000u,
                      (dst_pa & 0x3FFFFFFFu) | 0x80000000u,
                      copy_len);
    }

    w1 = ((uint32_t)foe_entry & 0xFFFFu) |
         (((uint32_t)crsn & 0x1Fu) << 16) |
         (((uint32_t)src_port & 0x3Fu) << 26);

    w0 = 1u |
         (((uint32_t)cur_len & 0x3FFFu) << 1) |
         (((uint32_t)pkt_len & 0x3FFFu) << 15) |
         (((uint32_t)ppe_valid & 1u) << 29);

    d->hdr_w0 = hdr_w0;
    d->info = w1;
    wfo_fence();
    d->ctrl = w0; /* bit 0 = DONE written last */
    wfo_fence();

    next_idx = dma_idx + 1u;
    if (next_idx >= ring_cnt)
        next_idx = 0u;
    wfo_hw_w32(dma_reg, next_idx);
    g_mt7996_wfo.stats.hostadpt_rx_pkts++;
    return 0;
}

/*
 * Drain slow-path RX queue for @band (0 -> RX0, 1 -> RX1) into HostADPT.
 */
int mt7996_hostadpt_drain_rx(uint32_t band, uint32_t budget)
{
    uint32_t b = band ? 1u : 0u;
    struct wfo_slow_rx_item *q = wfo_slow_rx_queue(b);
    uint16_t idx;
    uint32_t processed = 0u;

    if (g_mt7996_wfo.hadpt_reinit_rx)
        mt7996_hostadpt_refresh_rings();
    if (!g_mt7996_wfo.hadpt_rx_pa[b] || !g_mt7996_wfo.pkt_base_pa)
        return 0;

    idx = g_mt7996_wfo.slow_rx_cons[b];
    while (processed < budget) {
        volatile struct wfo_slow_rx_item *slot = &q[idx];
        uint8_t flags = slot->flags;
        int32_t buf_id;
        uint16_t pkt_len, cur_len, foe_entry;
        uint8_t crsn, ppe_valid, src_port;
        uint32_t buf_base_pa, src_pa, hdr_w0 = 0u;

        if ((flags & 1u) == 0u)
            break;

        buf_id = slot->buf_id;
        pkt_len = slot->pkt_len;
        cur_len = slot->cur_len;
        foe_entry = slot->foe_entry;
        crsn = slot->crsn;
        ppe_valid = (uint8_t)((flags >> 1) & 1u);
        src_port = (uint8_t)(flags >> 2);

        if (buf_id >= 0 && pkt_len > 0u) {
            const uint32_t *hdr;

            buf_base_pa = g_mt7996_wfo.pkt_base_pa +
                          ((uint32_t)buf_id << MT7996_WFO_PKT_STRIDE_SHIFT);
            hdr = (const uint32_t *)wfo_dram_uncached(buf_base_pa);
            if (hdr)
                hdr_w0 = hdr[0];
            src_pa = buf_base_pa + MT7996_WFO_RX_HEADROOM;

            if (hadpt_submit_rx_one(b, src_pa, pkt_len, cur_len, foe_entry,
                                    crsn, ppe_valid, src_port, hdr_w0) != 0)
                break;

            mt7996_pool_free_rx((uint16_t)buf_id);
        } else if (buf_id >= 0) {
            mt7996_pool_free_rx((uint16_t)buf_id);
        }

        slot->buf_id = -1;
        slot->foe_entry = 0u;
        slot->pkt_len = 0u;
        slot->cur_len = 0u;
        slot->crsn = 0u;
        wfo_fence();
        slot->flags = 0u;
        wfo_fence();

        idx = (uint16_t)((idx + 1u) & (MT7996_WFO_SLOW_RX_DEPTH - 1u));
        g_mt7996_wfo.slow_rx_cons[b] = idx;
        processed++;
    }
    return (processed > 0u) ? 1 : 0;
}
