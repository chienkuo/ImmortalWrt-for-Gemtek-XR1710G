/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room MT7996 (Eagle) HW-RRO v3.0 RX Pipeline:
 *  - Hart 6: ind_cmd Ring Part 1 (1536x8B -> addr_elem/session -> 128B msdu_pg
 *            walk -> Hart 5 fast-path ring or Hart 3 slow-path + ACK_SN)
 *  - Hart 5: ind_cmd Ring Part 2 (2048x16B -> 802.3 hdr_off -> FE TDMA TX0,
 *            or raw 802.11 -> Hart 3 slow-path)
 *  - Hart 1: 5-Ring Refill Engine (RRO_BAND0 1536, RRO_BAND2 1024,
 *            MSDU_PG_BAND0 256, MSDU_PG_BAND1 512, MSDU_PG_BAND2 1024)
 */
#include "mt7996_wfo_hw.h"

#define RRO_ADDR_ELEM_ENTRIES_PER_BLK   (1024u * 8u) /* 8 sessions * 1024 SNs = 8192 * 8B = 64 KiB? Wait: 128 blocks cover 1024 sessions */

void mt7996_rro_init_ind_cmd_ring(uint32_t size)
{
    struct mt7996_ind_cmd *ring = wfo_ind_cmd_ring();
    uint32_t i;

    /* main_base is only valid after pool_init_sram; writing the ring before
     * that dereferences VA 0x10000 and hangs hart0 on the bus fabric. */
    if (!g_mt7996_wfo.sram_ready)
        return;
    if (size == 0u || size > MT7996_WFO_IND_CMD_DEPTH)
        size = MT7996_WFO_IND_CMD_DEPTH;
    g_mt7996_wfo.ind_cmd_size = size;
    for (i = 0u; i < size; i++) {
        ring[i].w0 = 0u;
        ring[i].w1 = 0xE0000000u; /* magic_cnt = 7 (not yet written by HW) */
    }
    g_mt7996_wfo.ind_cmd_idx = 0u;
    g_mt7996_wfo.ind_cmd_magic = 0u;
    wfo_fence();
}

int mt7996_rro_init_msdu_pg_ring(uint32_t band, uint32_t size)
{
    uint32_t max_sz = (band == 0u) ? MT7996_WFO_MSDU_PG_B0_DEPTH :
                      (band == 1u) ? MT7996_WFO_MSDU_PG_B1_DEPTH :
                                     MT7996_WFO_MSDU_PG_B2_DEPTH;
    struct mt7996_wfdma_desc *ring;
    uint32_t i;

    if (band >= 3u || !g_mt7996_wfo.ba_base_pa)
        return -1;
    if (size == 0u || size > max_sz)
        size = max_sz;
    g_mt7996_wfo.msdu_pg_size[band] = size;
    ring = wfo_msdu_pg_ring(band);

    for (i = 0u; i < size; i++) {
        int pg_id = mt7996_pool_alloc_msdu_pg();
        uint32_t pg_pa;

        if (pg_id < 0)
            return -1;
        pg_pa = ((g_mt7996_wfo.ba_base_pa +
                  ((uint32_t)pg_id << MT7996_WFO_MSDU_PG_SHIFT)) &
                 0x3FFFFFFFu) | 0x80000000u;
        ring[i].ctrl = 0u;
        ring[i].buf0 = pg_pa;
        ring[i].buf1 = ((uint32_t)pg_id) << 16;
        ring[i].info = 0u;
        wfo_fence();
        ring[i].ctrl = MT7996_RXDMAD_CTRL_MSDU_PG; /* 0x00800100 written last */
    }
    g_mt7996_wfo.msdu_pg_idx[band] = 0u;
    g_mt7996_wfo.msdu_pg_magic[band] = 0u;
    g_mt7996_wfo.msdu_pg_batch[band] = 0u;
    wfo_fence();
    return 0;
}

int mt7996_rro_init_rx_ring(uint32_t band, uint32_t size)
{
    uint32_t b = (band != 0u) ? 1u : 0u;
    uint32_t max_sz = b ? MT7996_WFO_RRO_BAND2_DEPTH : MT7996_WFO_RRO_BAND0_DEPTH;
    struct mt7996_wfdma_desc *ring = b ? wfo_rro_b2_ring() : wfo_rro_b0_ring();
    uint32_t i;

    if (!g_mt7996_wfo.pkt_base_pa)
        return -1;
    if (size == 0u || size > max_sz)
        size = max_sz;
    if (b) {
        g_mt7996_wfo.rro_b2_size = size;
        g_mt7996_wfo.rro_b2_idx = 0u;
        g_mt7996_wfo.rro_b2_magic = 0u;
        g_mt7996_wfo.rro_b2_batch = 0u;
    } else {
        g_mt7996_wfo.rro_b0_size = size;
        g_mt7996_wfo.rro_b0_idx = 0u;
        g_mt7996_wfo.rro_b0_magic = 0u;
        g_mt7996_wfo.rro_b0_batch = 0u;
    }

    for (i = 0u; i < size; i++) {
        int buf_id = mt7996_pool_alloc_rx();
        uint32_t buf_pa;

        if (buf_id < 0)
            return -1;
        buf_pa = (((g_mt7996_wfo.pkt_base_pa +
                    ((uint32_t)buf_id << MT7996_WFO_PKT_STRIDE_SHIFT)) &
                   0x3FFFFFFFu) | 0x80000000u) + MT7996_WFO_RX_HEADROOM;
        ring[i].ctrl = 0u;
        ring[i].buf0 = buf_pa;
        ring[i].buf1 = ((uint32_t)buf_id) << 16;
        ring[i].info = 0u;
        wfo_fence();
        ring[i].ctrl = MT7996_RXDMAD_CTRL_RRO; /* 0x07000100 written last */
    }
    wfo_fence();
    return 0;
}

void mt7996_rro_reset_addr_elem(uint32_t elem_idx)
{
    struct mt7996_rro_addr_elem *tbl;
    uint32_t i;

    if (elem_idx >= MT7996_WFO_ADDR_ELEM_NUM || !g_mt7996_wfo.addr_elem_pa[elem_idx])
        return;
    tbl = (struct mt7996_rro_addr_elem *)
        wfo_dram_uncached(g_mt7996_wfo.addr_elem_pa[elem_idx]);
    if (!tbl)
        return;
    /* Each addr_elem covers 8 BA sessions x 1024 SNs = 8192 entries (64 KiB) */
    for (i = 0u; i < RRO_ADDR_ELEM_ENTRIES_PER_BLK; i++) {
        tbl[i].w0 = 0u;
        tbl[i].w1 = 0xFF000000u; /* signature byte[7] = 0xff (invalid) */
    }
    wfo_fence();
}

void mt7996_rro_reset_session_table(void)
{
    struct mt7996_rro_addr_elem *tbl;
    uint32_t i;

    if (!g_mt7996_wfo.session_pa)
        return;
    tbl = (struct mt7996_rro_addr_elem *)wfo_dram_uncached(g_mt7996_wfo.session_pa);
    if (!tbl)
        return;
    for (i = 0u; i < MT7996_WFO_SESSION_NUM; i++) {
        tbl[i].w0 = 0u;
        tbl[i].w1 = 0xFF000000u;
    }
    wfo_fence();
}

void mt7996_rro_reset_ba_session(uint32_t se_id)
{
    if (se_id == MT7996_WFO_SESSION_NUM) {
        mt7996_rro_reset_session_table();
        return;
    }
    if (se_id < MT7996_WFO_SESSION_NUM) {
        uint32_t blk = se_id >> 3;
        uint32_t off = (se_id & 7u) << 10;
        struct mt7996_rro_addr_elem *tbl;
        uint32_t i;

        if (!g_mt7996_wfo.addr_elem_pa[blk])
            return;
        tbl = (struct mt7996_rro_addr_elem *)
            wfo_dram_uncached(g_mt7996_wfo.addr_elem_pa[blk]);
        if (!tbl)
            return;
        for (i = 0u; i < 1024u; i++) {
            tbl[off + i].w0 = 0u;
            tbl[off + i].w1 = 0xFF000000u;
        }
        wfo_fence();
    }
}

static struct mt7996_rro_addr_elem *rro_lookup_elem(uint32_t se_id, uint32_t sn)
{
    if (se_id == MT7996_WFO_SESSION_NUM) {
        struct mt7996_rro_addr_elem *sess;

        if (!g_mt7996_wfo.session_pa)
            return NULL;
        sess = (struct mt7996_rro_addr_elem *)wfo_dram_uncached(g_mt7996_wfo.session_pa);
        return sess ? &sess[sn & 0x3FFu] : NULL;
    }
    if (se_id < MT7996_WFO_SESSION_NUM) {
        uint32_t blk = se_id >> 3;
        uint32_t idx = ((se_id & 7u) << 10) | (sn & 0x3FFu);
        struct mt7996_rro_addr_elem *tbl;

        if (!g_mt7996_wfo.addr_elem_pa[blk])
            return NULL;
        tbl = (struct mt7996_rro_addr_elem *)
            wfo_dram_uncached(g_mt7996_wfo.addr_elem_pa[blk]);
        return tbl ? &tbl[idx] : NULL;
    }
    return NULL;
}

static void rro_walk_msdu_pg_chain(uint32_t pg_pa, uint32_t se_id,
                                   uint32_t ind_reason)
{
    uint32_t guard = 32u;

    while (pg_pa != 0u && guard-- > 0u) {
        struct mt7996_msdu_pg *pg =
            (struct mt7996_msdu_pg *)wfo_dram_cached(pg_pa);
        uint32_t next_pg;
        uint32_t ctrl;
        uint32_t i;
        uint32_t pg_id;

        if (!pg)
            break;
        wfo_dcache_inv_range(pg, sizeof(*pg));
        next_pg = pg->next_pg_paddr;
        ctrl = pg->ctrl;

        for (i = 0u; i < 5u; i++) {
            uint32_t mw1 = pg->msdu[i].w1;
            uint32_t mw4 = pg->msdu[i].w4;
            uint16_t buf_id = (uint16_t)(mw4 & 0xFFFFu);
            uint16_t sdl0 = (uint16_t)((mw1 >> 16) & 0x3FFFu);
            uint32_t multi_seg = ((mw1 >> 30) ^ 1u) & 1u;
            uint32_t hdr_off_en = (((mw1 >> 14) & 3u) == 1u) ? 1u : 0u;
            uint32_t hdr_off = (mw1 >> 4) & 0x7Fu;
            uint32_t band = (mw4 >> 16) & 1u;
            uint32_t meta;

            if (sdl0 == 0u)
                break;

            /* Pack metadata identically to Hart 5 / TDMA PPE-miss expectations:
             * bit0=band, bit1=hdr_off_en, [16:3]=sdl0, [23:17]=hdr_off (hdr_off<<17)
             */
            meta = (band & 1u) |
                   (hdr_off_en << 1) |
                   (((uint32_t)sdl0 & 0x3FFFu) << 3) |
                   ((hdr_off & 0x7Fu) << 17);

            /* Store metadata at byte +0 of the 128B headroom for PPE-miss recovery */
            if (g_mt7996_wfo.pkt_base_pa && buf_id < MT7996_WFO_RX_BUF_COUNT) {
                uint32_t hdr_pa = g_mt7996_wfo.pkt_base_pa +
                                  ((uint32_t)buf_id << MT7996_WFO_PKT_STRIDE_SHIFT);
                uint32_t *hdr = (uint32_t *)wfo_dram_uncached(hdr_pa);
                if (hdr)
                    hdr[0] = meta;
            }

            if (ind_reason == 0u && !g_mt7996_wfo.is_force_to_cpu &&
                se_id != MT7996_WFO_SESSION_NUM && multi_seg == 0u) {
                if (mt7996_part12_push(buf_id, meta) == 0) {
                    g_mt7996_wfo.stats.rro_msdus_fast++;
                } else {
                    mt7996_pool_free_rx(buf_id);
                }
            } else {
                if (mt7996_slow_rx_push(band, (int32_t)buf_id, sdl0, sdl0,
                                        0u, 0u, 0u, (uint8_t)ind_reason) == 0) {
                    g_mt7996_wfo.stats.rro_msdus_slow++;
                } else {
                    mt7996_pool_free_rx(buf_id);
                }
            }
        }

        /* Recycle 128B MSDU page back to 8192-entry free ring */
        if (g_mt7996_wfo.ba_base_pa) {
            pg_id = ((pg_pa & 0x3FFFFFFFu) -
                     (g_mt7996_wfo.ba_base_pa & 0x3FFFFFFFu)) >>
                    MT7996_WFO_MSDU_PG_SHIFT;
            if (pg_id < MT7996_WFO_MSDU_PG_COUNT)
                mt7996_pool_free_msdu_pg((uint16_t)pg_id);
        }

        if ((ctrl & 0x80000000u) != 0u)
            break;
        pg_pa = next_pg;
    }
}

/*
 * Hart 6: MT7996 HW-RRO v3.0 ind_cmd Ring Consumer (Part 1).
 */
int mt7996_rro_poll_ind_part1(uint32_t budget)
{
    struct mt7996_ind_cmd *ring = wfo_ind_cmd_ring();
    uint32_t ring_sz = g_mt7996_wfo.ind_cmd_size;
    uint16_t idx = g_mt7996_wfo.ind_cmd_idx;
    uint8_t magic = g_mt7996_wfo.ind_cmd_magic;
    uint32_t processed = 0u;
    uint32_t kick_batch = 0u;

    if (!g_mt7996_wfo.rro_active || ring_sz == 0u)
        return 0;

    while (processed < budget) {
        volatile struct mt7996_ind_cmd *cmd = &ring[idx];
        uint32_t w1 = cmd->w1;
        uint32_t w0;
        uint32_t se_id, start_sn, ind_reason, ind_cnt;
        uint32_t k, last_sn = 0u;

        if ((w1 >> 29) != (uint32_t)magic)
            break;

        w0 = cmd->w0;
        se_id = w0 & 0xFFFu;
        start_sn = (w0 >> 16) & 0xFFFu;
        ind_reason = w0 >> 28;
        ind_cnt = w1 & 0x1FFFu;

        for (k = 0u; k < ind_cnt; k++) {
            uint32_t sn = (start_sn + k) & 0xFFFu;
            struct mt7996_rro_addr_elem *elem = rro_lookup_elem(se_id, sn);

            last_sn = sn;
            if (elem) {
                uint32_t ew1 = elem->w1;
                uint32_t sig = (ew1 >> 24) & 0xFFu;
                uint32_t expect_sig = (sn >> 10) & 0x3u;

                if (sig == expect_sig) {
                    uint32_t pg_pa = elem->w0;

                    /* Invalidate signature byte[7] = 0xff before walking */
                    elem->w1 = (ew1 & 0x00FFFFFFu) | 0xFF000000u;
                    wfo_fence();
                    rro_walk_msdu_pg_chain(pg_pa, se_id, ind_reason);
                }
            }

            /* ACK SN every 4 sequence numbers */
            if (((k + 1u) & 3u) == 0u && g_mt7996_wfo.pcie_ack_sn_reg) {
                wfo_hw_w32(g_mt7996_wfo.pcie_ack_sn_reg, (sn << 16) | se_id);
                g_mt7996_wfo.stats.rro_ack_sn_writes++;
            }
        }

        if (ind_cnt > 0u && (ind_cnt & 3u) != 0u && g_mt7996_wfo.pcie_ack_sn_reg) {
            wfo_hw_w32(g_mt7996_wfo.pcie_ack_sn_reg, (last_sn << 16) | se_id);
            g_mt7996_wfo.stats.rro_ack_sn_writes++;
        }

        idx++;
        if (idx >= ring_sz) {
            idx = 0u;
            magic = (uint8_t)((magic + 1u) & 7u);
            if (magic == 7u)
                magic = 0u;
        }
        processed++;
        kick_batch++;
        g_mt7996_wfo.stats.rro_ind_cmds++;

        if (kick_batch >= 128u && g_mt7996_wfo.pcie_ind_cmd_reg) {
            uint32_t prev = (idx == 0u) ? (ring_sz - 1u) : (uint32_t)(idx - 1u);
            wfo_hw_w32(g_mt7996_wfo.pcie_ind_cmd_reg + 0x08u, prev);
            kick_batch = 0u;
        }
    }

    if (kick_batch > 0u && g_mt7996_wfo.pcie_ind_cmd_reg) {
        uint32_t prev = (idx == 0u) ? (ring_sz - 1u) : (uint32_t)(idx - 1u);
        wfo_hw_w32(g_mt7996_wfo.pcie_ind_cmd_reg + 0x08u, prev);
    }

    g_mt7996_wfo.ind_cmd_idx = idx;
    g_mt7996_wfo.ind_cmd_magic = magic;
    return (processed > 0u) ? 1 : 0;
}

/*
 * Hart 5: ind_cmd Part 2 -> 802.3 frames into FE TDMA TX Ring 0 (PPE1/PPE2);
 * raw 802.11 frames forwarded to Hart 3 slow-path RX.
 */
int mt7996_rro_poll_ind_part2(uint32_t budget)
{
    struct wfo_part12_item *ring = wfo_part12_ring();
    uint16_t idx = g_mt7996_wfo.part12_cons;
    uint32_t processed = 0u;

    if (!g_mt7996_wfo.rro_active || !g_mt7996_wfo.pkt_base_pa)
        return 0;

    while (processed < budget) {
        volatile struct wfo_part12_item *slot = &ring[idx];
        uint32_t state = slot->state;
        uint16_t buf_id;
        uint32_t meta;
        uint16_t sdl0;
        uint32_t band;

        if (state != WFO_PART12_STATE_VALID)
            break;

        buf_id = (uint16_t)(slot->buf_id & 0xFFFFu);
        meta = slot->meta;
        sdl0 = (uint16_t)((meta >> 3) & 0x3FFFu);
        band = meta & 1u;

        /* Mark consumed with sentinel 254 matching verified firmware protocol */
        slot->state = WFO_PART12_STATE_CONSUMED;
        wfo_fence();

        if ((meta & 2u) != 0u) {
            /* 802.3 header-translated frame: strip RXD offset + 2B alignment pad */
            uint32_t hdr_off = (meta >> 16) & 0xFEu; /* hdr_off * 2 bytes */
            uint32_t total_skip = hdr_off + 2u;
            uint32_t eth_pa = g_mt7996_wfo.pkt_base_pa +
                              ((uint32_t)buf_id << MT7996_WFO_PKT_STRIDE_SHIFT) +
                              MT7996_WFO_RX_HEADROOM + total_skip;
            uint16_t eth_len = (sdl0 > total_skip) ? (uint16_t)(sdl0 - total_skip) : 0u;

            if (eth_len == 0u ||
                mt7996_tdma_tx_enqueue(buf_id, eth_pa, eth_len) != 0) {
                /* Fallback to slow-path if TDMA TX0 ring temporarily full */
                if (mt7996_slow_rx_push(band, (int32_t)buf_id, sdl0, sdl0,
                                        0u, 0u, 0u, 0u) != 0)
                    mt7996_pool_free_rx(buf_id);
            }
        } else {
            /* Non-802.3 (raw 802.11 / mgmt): forward to HostADPT slow-path */
            if (mt7996_slow_rx_push(band, (int32_t)buf_id, sdl0, sdl0,
                                    0u, 0u, 0u, 0u) != 0)
                mt7996_pool_free_rx(buf_id);
        }

        idx = (uint16_t)((idx + 1u) & (MT7996_WFO_PART12_DEPTH - 1u));
        g_mt7996_wfo.part12_cons = idx;
        processed++;
    }
    return (processed > 0u) ? 1 : 0;
}

static int refill_rro_rx_ring(struct mt7996_wfdma_desc *ring, uint32_t ring_sz,
                              uint32_t pcie_reg, uint32_t *idx_p,
                              uint8_t *magic_p, uint8_t *batch_p,
                              uint8_t batch_thresh, uint32_t stat_idx,
                              uint32_t budget)
{
    uint32_t dma_idx;
    uint32_t idx = *idx_p;
    uint8_t magic = *magic_p;
    uint8_t batch = *batch_p;
    uint32_t refilled = 0u;

    if (!pcie_reg || ring_sz == 0u || !g_mt7996_wfo.pkt_base_pa)
        return 0;

    dma_idx = wfo_hw_r32(pcie_reg + 0x0Cu);
    if (dma_idx >= ring_sz)
        return 0;

    while (idx != dma_idx && refilled < budget) {
        int buf_id = mt7996_pool_alloc_rx();
        uint32_t buf_pa;
        volatile struct mt7996_wfdma_desc *d = &ring[idx];

        if (buf_id < 0)
            break;
        if (idx == 0u)
            magic = (uint8_t)((magic + 1u) & 0xFu);

        buf_pa = (((g_mt7996_wfo.pkt_base_pa +
                    ((uint32_t)buf_id << MT7996_WFO_PKT_STRIDE_SHIFT)) &
                   0x3FFFFFFFu) | 0x80000000u) + MT7996_WFO_RX_HEADROOM;
        d->ctrl = 0u;
        d->buf0 = buf_pa;
        d->buf1 = ((uint32_t)buf_id) << 16;
        d->info = ((uint32_t)magic) << 28;
        wfo_fence();
        d->ctrl = MT7996_RXDMAD_CTRL_RRO; /* 0x07000100 commit */
        wfo_fence();

        batch++;
        if (batch >= batch_thresh) {
            wfo_hw_w32(pcie_reg + 0x08u, idx);
            batch = 0u;
        }
        idx++;
        if (idx >= ring_sz)
            idx = 0u;
        refilled++;
        g_mt7996_wfo.stats.rro_refills[stat_idx]++;
    }

    if (batch > 0u && refilled > 0u) {
        uint32_t prev = (idx == 0u) ? (ring_sz - 1u) : (idx - 1u);
        wfo_hw_w32(pcie_reg + 0x08u, prev);
        batch = 0u;
    }

    *idx_p = idx;
    *magic_p = magic;
    *batch_p = batch;
    return (refilled > 0u) ? 1 : 0;
}

static int refill_msdu_pg_ring(uint32_t band, uint32_t budget)
{
    struct mt7996_wfdma_desc *ring = wfo_msdu_pg_ring(band);
    uint32_t ring_sz = g_mt7996_wfo.msdu_pg_size[band];
    uint32_t pcie_reg = g_mt7996_wfo.pcie_msdu_pg_reg[band];
    uint32_t dma_idx;
    uint32_t idx = g_mt7996_wfo.msdu_pg_idx[band];
    uint8_t magic = g_mt7996_wfo.msdu_pg_magic[band];
    uint8_t batch = g_mt7996_wfo.msdu_pg_batch[band];
    uint32_t refilled = 0u;

    if (!pcie_reg || ring_sz == 0u || !g_mt7996_wfo.ba_base_pa)
        return 0;

    dma_idx = wfo_hw_r32(pcie_reg + 0x0Cu);
    if (dma_idx >= ring_sz)
        return 0;

    while (idx != dma_idx && refilled < budget) {
        int pg_id = mt7996_pool_alloc_msdu_pg();
        uint32_t pg_pa;
        volatile struct mt7996_wfdma_desc *d = &ring[idx];

        if (pg_id < 0)
            break;
        if (idx == 0u)
            magic = (uint8_t)((magic + 1u) & 0xFu);

        pg_pa = ((g_mt7996_wfo.ba_base_pa +
                  ((uint32_t)pg_id << MT7996_WFO_MSDU_PG_SHIFT)) &
                 0x3FFFFFFFu) | 0x80000000u;
        d->buf0 = pg_pa;
        d->buf1 = ((uint32_t)pg_id) << 16;
        d->info = ((uint32_t)magic) << 28;
        wfo_fence();
        d->ctrl = MT7996_RXDMAD_CTRL_MSDU_PG; /* 0x00800100 commit */
        wfo_fence();

        batch++;
        if (batch >= 128u) {
            wfo_hw_w32(pcie_reg + 0x08u, idx);
            batch = 0u;
        }
        idx++;
        if (idx >= ring_sz)
            idx = 0u;
        refilled++;
        g_mt7996_wfo.stats.rro_refills[2u + band]++;
    }

    if (batch > 0u && refilled > 0u) {
        uint32_t prev = (idx == 0u) ? (ring_sz - 1u) : (idx - 1u);
        wfo_hw_w32(pcie_reg + 0x08u, prev);
        batch = 0u;
    }

    g_mt7996_wfo.msdu_pg_idx[band] = idx;
    g_mt7996_wfo.msdu_pg_magic[band] = magic;
    g_mt7996_wfo.msdu_pg_batch[band] = batch;
    return (refilled > 0u) ? 1 : 0;
}

/*
 * Hart 1: Refill all 5 MT7996 RX rings (RRO Band0/2 + MSDU_PG Band0/1/2).
 */
int mt7996_rro_poll_refill(uint32_t budget)
{
    int did = 0;

    if (!g_mt7996_wfo.rro_active)
        return 0;

    if (refill_rro_rx_ring(wfo_rro_b0_ring(), g_mt7996_wfo.rro_b0_size,
                           g_mt7996_wfo.pcie_rro_b0_reg,
                           &g_mt7996_wfo.rro_b0_idx,
                           &g_mt7996_wfo.rro_b0_magic,
                           &g_mt7996_wfo.rro_b0_batch,
                           128u, 0u, budget))
        did = 1;

    if (refill_rro_rx_ring(wfo_rro_b2_ring(), g_mt7996_wfo.rro_b2_size,
                           g_mt7996_wfo.pcie_rro_b2_reg,
                           &g_mt7996_wfo.rro_b2_idx,
                           &g_mt7996_wfo.rro_b2_magic,
                           &g_mt7996_wfo.rro_b2_batch,
                           64u, 1u, budget))
        did = 1;

    if (refill_msdu_pg_ring(0u, budget))
        did = 1;
    if (refill_msdu_pg_ring(1u, budget))
        did = 1;
    if (refill_msdu_pg_ring(2u, budget))
        did = 1;

    return did;
}
