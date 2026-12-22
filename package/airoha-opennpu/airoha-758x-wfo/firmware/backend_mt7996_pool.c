/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room MT7996 WFO BufID pools (16K RX, 28K TX, 8K MSDU_PG) and
 * lockless cross-hart SPSC queues residing in AN7581 on-chip SRAM.
 *
 * Includes dynamic bounds-safe tx-bufid clearing (using token_size * 2 rather
 * than an unbounded 56 KiB memset) to avoid corrupting adjacent reserved memory
 * on mainline DTS profiles while remaining 100% compatible with 64 KiB layouts.
 */
#include "mt7996_wfo_hw.h"

struct mt7996_wfo_ctx g_mt7996_wfo;

#ifdef WFO_MT7996_HOST_TEST
static const struct mt7996_wfo_host_ops *g_host_ops;

void mt7996_wfo_set_host_ops(const struct mt7996_wfo_host_ops *ops)
{
    g_host_ops = ops;
}

uint32_t wfo_hw_r32(uint32_t addr)
{
    return (g_host_ops && g_host_ops->mmio_r32) ? g_host_ops->mmio_r32(addr) : 0u;
}

void wfo_hw_w32(uint32_t addr, uint32_t val)
{
    if (g_host_ops && g_host_ops->mmio_w32)
        g_host_ops->mmio_w32(addr, val);
}

void *wfo_dram_uncached(uint32_t paddr)
{
    return (g_host_ops && g_host_ops->dram_ptr) ? g_host_ops->dram_ptr(paddr) : NULL;
}

void *wfo_dram_cached(uint32_t paddr)
{
    return (g_host_ops && g_host_ops->dram_ptr) ? g_host_ops->dram_ptr(paddr) : NULL;
}

int wfo_gdma_copy(uint32_t ch, uint32_t src_pa, uint32_t dst_pa, uint32_t len)
{
    if (g_host_ops && g_host_ops->gdma_copy)
        return g_host_ops->gdma_copy(ch, src_pa, dst_pa, len);
    return -1;
}

uint32_t wfo_sram_phys(const void *va)
{
    if (g_host_ops && g_host_ops->sram_to_pa)
        return g_host_ops->sram_to_pa(va);
    return (uint32_t)(uintptr_t)va;
}
#endif

static uint32_t wfo_active_tx_cap(void)
{
    uint32_t cap = g_mt7996_wfo.token_size;

    if (cap < MT7996_WFO_TX_TOKEN_MIN || cap > MT7996_WFO_TX_BUF_MAX)
        cap = MT7996_WFO_TX_TOKEN_DEFAULT;
    return cap;
}

void mt7996_pool_clear_tx_bufid_table(void)
{
    uint32_t count;
    uint16_t *tbl;
    uint32_t i;

    if (!g_mt7996_wfo.tx_bufid_base_pa)
        return;
    tbl = (uint16_t *)wfo_dram_uncached(g_mt7996_wfo.tx_bufid_base_pa);
    if (!tbl)
        return;
    /*
     * Bound zero-fill to actual active token_size entries (capped to
     * MT7996_WFO_TX_BUF_MAX) so boards with smaller DTS tx-bufid regions
     * are never corrupted.
     */
    count = wfo_active_tx_cap();
    for (i = 0u; i < count; i++)
        tbl[i] = 0u;
    wfo_fence();
}

void mt7996_pool_reset_all(void)
{
    uint16_t *rx_ring;
    uint16_t *tx_ring;
    uint16_t *pg_ring;
    struct wfo_part12_item *p12;
    uint32_t tx_cap;
    uint32_t i;

    if (!g_mt7996_wfo.sram_ready)
        return;

    wfo_mutex_lock(MT7996_MUTEX_RX_POOL_ALLOC);
    wfo_mutex_lock(MT7996_MUTEX_RX_POOL_FREE);
    rx_ring = wfo_rx_bufid_free_ring();
    for (i = 0u; i < MT7996_WFO_RX_BUF_COUNT; i++)
        rx_ring[i] = (uint16_t)i;
    g_mt7996_wfo.rx_pool_head = 0u;
    g_mt7996_wfo.rx_pool_tail = (uint16_t)(MT7996_WFO_RX_BUF_COUNT - 1u);
    wfo_fence();
    wfo_mutex_unlock(MT7996_MUTEX_RX_POOL_FREE);
    wfo_mutex_unlock(MT7996_MUTEX_RX_POOL_ALLOC);

    wfo_mutex_lock(MT7996_MUTEX_TX_POOL_ALLOC);
    wfo_mutex_lock(MT7996_MUTEX_TX_POOL_FREE);
    tx_ring = wfo_tx_bufid_free_ring();
    tx_cap = wfo_active_tx_cap();
    for (i = 0u; i < tx_cap; i++)
        tx_ring[i] = (uint16_t)i;
    g_mt7996_wfo.tx_pool_head = 0u;
    g_mt7996_wfo.tx_pool_tail = (uint16_t)(tx_cap - 1u);
    wfo_fence();
    wfo_mutex_unlock(MT7996_MUTEX_TX_POOL_FREE);
    wfo_mutex_unlock(MT7996_MUTEX_TX_POOL_ALLOC);

    pg_ring = wfo_msdu_pg_free_ring();
    for (i = 0u; i < MT7996_WFO_MSDU_PG_COUNT; i++)
        pg_ring[i] = (uint16_t)i;
    g_mt7996_wfo.pg_pool_head = 0u;
    g_mt7996_wfo.pg_pool_tail = (uint16_t)(MT7996_WFO_MSDU_PG_COUNT - 1u);

    p12 = wfo_part12_ring();
    memset(p12, 0, sizeof(*p12) * MT7996_WFO_PART12_DEPTH);
    g_mt7996_wfo.part12_prod = 0u;
    g_mt7996_wfo.part12_cons = 0u;

    memset(wfo_slow_rx_queue(0u), 0,
           sizeof(struct wfo_slow_rx_item) * MT7996_WFO_SLOW_RX_DEPTH);
    memset(wfo_slow_rx_queue(1u), 0,
           sizeof(struct wfo_slow_rx_item) * MT7996_WFO_SLOW_RX_DEPTH);
    memset(wfo_slow_tx_queue(0u), 0,
           sizeof(struct wfo_slow_tx_item) * MT7996_WFO_SLOW_TX_DEPTH);
    memset(wfo_slow_tx_queue(1u), 0,
           sizeof(struct wfo_slow_tx_item) * MT7996_WFO_SLOW_TX_DEPTH);
    g_mt7996_wfo.slow_rx_prod[0] = 0u;
    g_mt7996_wfo.slow_rx_prod[1] = 0u;
    g_mt7996_wfo.slow_rx_cons[0] = 0u;
    g_mt7996_wfo.slow_rx_cons[1] = 0u;
    g_mt7996_wfo.slow_tx_prod[0] = 0u;
    g_mt7996_wfo.slow_tx_prod[1] = 0u;
    g_mt7996_wfo.slow_tx_cons[0] = 0u;
    g_mt7996_wfo.slow_tx_cons[1] = 0u;

    mt7996_pool_clear_tx_bufid_table();
    wfo_fence();
}

int mt7996_pool_init_sram(uintptr_t l2c_base, uintptr_t main_base)
{
    if (!l2c_base || !main_base)
        return -1;
    g_mt7996_wfo.l2c_base = l2c_base;
    g_mt7996_wfo.main_base = main_base;
    if (g_mt7996_wfo.token_size == 0u)
        g_mt7996_wfo.token_size = MT7996_WFO_TX_TOKEN_DEFAULT;
    g_mt7996_wfo.sram_ready = 1u;
    mt7996_pool_reset_all();
    return 0;
}

int mt7996_pool_alloc_rx(void)
{
    uint16_t head, tail, next;
    uint16_t id;

    wfo_mutex_lock(MT7996_MUTEX_RX_POOL_ALLOC);
    head = g_mt7996_wfo.rx_pool_head;
    tail = g_mt7996_wfo.rx_pool_tail;
    if (head == tail) {
        wfo_mutex_unlock(MT7996_MUTEX_RX_POOL_ALLOC);
        g_mt7996_wfo.stats.pool_rx_alloc_fail++;
        return -1;
    }
    id = wfo_rx_bufid_free_ring()[head];
    next = (uint16_t)((head + 1u) & (MT7996_WFO_RX_BUF_COUNT - 1u));
    g_mt7996_wfo.rx_pool_head = next;
    wfo_fence();
    wfo_mutex_unlock(MT7996_MUTEX_RX_POOL_ALLOC);
    return (int)id;
}

void mt7996_pool_free_rx(uint16_t buf_id)
{
    uint16_t tail, next;

    if (buf_id >= MT7996_WFO_RX_BUF_COUNT)
        return;
    wfo_mutex_lock(MT7996_MUTEX_RX_POOL_FREE);
    tail = g_mt7996_wfo.rx_pool_tail;
    next = (uint16_t)((tail + 1u) & (MT7996_WFO_RX_BUF_COUNT - 1u));
    if (next != g_mt7996_wfo.rx_pool_head) {
        wfo_rx_bufid_free_ring()[tail] = buf_id;
        wfo_fence();
        g_mt7996_wfo.rx_pool_tail = next;
    }
    wfo_fence();
    wfo_mutex_unlock(MT7996_MUTEX_RX_POOL_FREE);
}

int mt7996_pool_alloc_tx(void)
{
    uint32_t cap = wfo_active_tx_cap();
    uint16_t head, tail, next;
    uint16_t id;

    wfo_mutex_lock(MT7996_MUTEX_TX_POOL_ALLOC);
    head = g_mt7996_wfo.tx_pool_head;
    tail = g_mt7996_wfo.tx_pool_tail;
    if (head == tail) {
        wfo_mutex_unlock(MT7996_MUTEX_TX_POOL_ALLOC);
        g_mt7996_wfo.stats.pool_tx_alloc_fail++;
        return -1;
    }
    id = wfo_tx_bufid_free_ring()[head];
    next = (uint16_t)(head + 1u);
    if (next >= cap)
        next = 0u;
    g_mt7996_wfo.tx_pool_head = next;
    wfo_fence();
    wfo_mutex_unlock(MT7996_MUTEX_TX_POOL_ALLOC);
    return (int)id;
}

void mt7996_pool_free_tx(uint16_t buf_id)
{
    uint32_t cap = wfo_active_tx_cap();
    uint16_t tail, next;

    if (buf_id >= cap)
        return;
    wfo_mutex_lock(MT7996_MUTEX_TX_POOL_FREE);
    tail = g_mt7996_wfo.tx_pool_tail;
    next = (uint16_t)(tail + 1u);
    if (next >= cap)
        next = 0u;
    if (next != g_mt7996_wfo.tx_pool_head) {
        wfo_tx_bufid_free_ring()[tail] = buf_id;
        wfo_fence();
        g_mt7996_wfo.tx_pool_tail = next;
    }
    wfo_fence();
    wfo_mutex_unlock(MT7996_MUTEX_TX_POOL_FREE);
}

int mt7996_pool_alloc_msdu_pg(void)
{
    uint16_t head = g_mt7996_wfo.pg_pool_head;
    uint16_t tail = g_mt7996_wfo.pg_pool_tail;
    uint16_t id;

    if (head == tail) {
        g_mt7996_wfo.stats.pool_pg_alloc_fail++;
        return -1;
    }
    id = wfo_msdu_pg_free_ring()[head];
    g_mt7996_wfo.pg_pool_head =
        (uint16_t)((head + 1u) & (MT7996_WFO_MSDU_PG_COUNT - 1u));
    wfo_fence();
    return (int)id;
}

void mt7996_pool_free_msdu_pg(uint16_t pg_id)
{
    uint16_t tail = g_mt7996_wfo.pg_pool_tail;
    uint16_t next = (uint16_t)((tail + 1u) & (MT7996_WFO_MSDU_PG_COUNT - 1u));

    if (pg_id >= MT7996_WFO_MSDU_PG_COUNT || next == g_mt7996_wfo.pg_pool_head)
        return;
    wfo_msdu_pg_free_ring()[tail] = pg_id;
    wfo_fence();
    g_mt7996_wfo.pg_pool_tail = next;
}

int mt7996_part12_push(uint16_t buf_id, uint32_t meta)
{
    uint16_t idx = g_mt7996_wfo.part12_prod;
    volatile struct wfo_part12_item *slot = &wfo_part12_ring()[idx];

    if (slot->state == WFO_PART12_STATE_VALID)
        return -1;
    slot->buf_id = buf_id;
    slot->meta = meta;
    slot->rsv = 0u;
    wfo_fence();
    slot->state = WFO_PART12_STATE_VALID;
    wfo_fence();
    g_mt7996_wfo.part12_prod =
        (uint16_t)((idx + 1u) & (MT7996_WFO_PART12_DEPTH - 1u));
    return 0;
}

int mt7996_slow_rx_push(uint32_t band, int32_t buf_id, uint16_t pkt_len,
                        uint16_t cur_len, uint16_t foe_entry, uint8_t crsn,
                        uint8_t ppe_valid, uint8_t src_port)
{
    uint32_t b = band ? 1u : 0u;
    uint16_t idx = g_mt7996_wfo.slow_rx_prod[b];
    volatile struct wfo_slow_rx_item *slot = &wfo_slow_rx_queue(b)[idx];

    if ((slot->flags & 1u) != 0u)
        return -1;
    slot->buf_id = buf_id;
    slot->foe_entry = foe_entry;
    slot->pkt_len = pkt_len;
    slot->cur_len = cur_len;
    slot->crsn = (uint8_t)(crsn & 0x1Fu);
    wfo_fence();
    slot->flags = (uint8_t)(1u | ((ppe_valid & 1u) << 1) | ((src_port & 0x3Fu) << 2));
    wfo_fence();
    g_mt7996_wfo.slow_rx_prod[b] =
        (uint16_t)((idx + 1u) & (MT7996_WFO_SLOW_RX_DEPTH - 1u));
    return 0;
}

int mt7996_slow_tx_push(uint32_t band, uint32_t txd_paddr, uint32_t skb_paddr,
                        uint16_t skb_len, uint16_t token_id)
{
    uint32_t b = band ? 1u : 0u;
    uint16_t idx = g_mt7996_wfo.slow_tx_prod[b];
    volatile struct wfo_slow_tx_item *slot = &wfo_slow_tx_queue(b)[idx];

    if (slot->valid != 0u)
        return -1;
    slot->txd_paddr = txd_paddr;
    slot->skb_paddr = skb_paddr;
    slot->skb_len = skb_len;
    slot->token_id = token_id;
    slot->band = (uint8_t)b;
    slot->rsv = 0u;
    wfo_fence();
    slot->valid = 1u;
    wfo_fence();
    g_mt7996_wfo.slow_tx_prod[b] =
        (uint16_t)((idx + 1u) & (MT7996_WFO_SLOW_TX_DEPTH - 1u));
    return 0;
}
