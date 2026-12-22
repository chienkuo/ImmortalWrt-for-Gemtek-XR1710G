/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room OpenNPU RV32IMAC multi-hart microkernel.
 *
 * - telemetry-only CHIP_ID/CHIP_VARIANT reads, no system reset writes and no
 *   stepping whitelist (spec 3.2);
 * - 256-byte aligned MBQ0..7 RPC receive with explicit D-cache invalidate
 *   before reading host data and clean+invalidate after writing;
 * - blocking requests complete through MBQn CTRL3 done/status, non-blocking
 *   requests are forwarded by hart 0 to MBQ8 (single writer, serialized);
 * - per-hart heartbeat, heartbeat/mailbox counters in shared SRAM;
 * - static plugin registration through the .npu_apps linker section.
 */
#include "npu_internal.h"
#include "npu_hw_an7581.h"
#include "npu_bridge.h"
#include "npu_shared.h"
#include "npu_sched.h"

#if defined(SOC_AN7552)
#define NPU_ACTIVE_HARTS 2u
#elif defined(SOC_AN7583)
#define NPU_ACTIVE_HARTS 6u
#elif defined(SOC_AN7581)
#define NPU_ACTIVE_HARTS 8u
#else
#error "SOC must be AN7552, AN7583 or AN7581"
#endif

#if defined(WIFI_NOWIFI)
#define NPU_WIFI_PROFILE 0u
#define NPU_WIFI_NAME "NOWIFI"
#elif defined(WIFI_MT7996)
#define NPU_WIFI_PROFILE 1u /* Eagle HW-RRO v3.0 (MT7996 BE19000) */
#define NPU_WIFI_NAME "EAGLE"
#elif defined(WIFI_MT7991) || defined(WIFI_MT7992) || defined(WIFI_MT7993) || defined(WIFI_MT7916)
#define NPU_WIFI_PROFILE 2u /* Kite HW-RRO v3.1 / BA */
#define NPU_WIFI_NAME "KITE"
#else
#define NPU_WIFI_PROFILE 1u
#define NPU_WIFI_NAME "EAGLE"
#endif

/* Weak hooks overridden by airoha-758x-wfo MT7996 backend when WIFI != NOWIFI. */
__attribute__((weak)) int npu_compat_wifi_mbox(void *buf, uint16_t len)
{
    (void)buf;
    (void)len;
    return NPU_RPC_FAIL;
}

__attribute__((weak)) void npu_wfo_hw_boot_init(void)
{
}

__attribute__((weak)) int npu_wfo_hw_poll_hart(uint32_t hart_id)
{
    (void)hart_id;
    return 0;
}

__attribute__((weak)) int npu_wfo_hw_owns_hostadpt(void)
{
    return 0;
}

__attribute__((weak)) void npu_wfo_hw_publish_telem(void *wfo_ctrl_dst)
{
    (void)wfo_ctrl_dst;
}

__attribute__((weak)) uint32_t npu_wfo_hw_compat_ver(void)
{
    return 0u;
}

#define NPU_MAX_APPS_PER_HART 8u
#define NPU_NOTIFY_ACK_SPINS  500000u

struct npu_shared npu_sh __attribute__((section(".shared_dsram"), used)) = {
    .magic = NPU_SHMEM_MAGIC,
    .abi_version = NPU_SHMEM_ABI_VERSION,
    .active_harts = NPU_ACTIVE_HARTS,
    .wifi_profile = NPU_WIFI_PROFILE,
};

extern const struct npu_hart_app *const __npu_apps_start[];
extern const struct npu_hart_app *const __npu_apps_end[];
extern uint8_t __shared_pool_start[];

struct npu_hart_local {
    const struct npu_hart_app *apps[NPU_MAX_APPS_PER_HART];
    uint32_t out_seq;
    uint8_t app_count;
    uint8_t booted;
    uint8_t tick_busy;
} __attribute__((aligned(64)));

static struct npu_hart_local g_hart_local[NPU_HARTS_MAX] __attribute__((aligned(64)));

void npu_hart_mark_busy(uint32_t hart_id)
{
    if (hart_id < NPU_HARTS_MAX)
        g_hart_local[hart_id].tick_busy = 1u;
}

uint32_t npu_active_harts(void)
{
    return NPU_ACTIVE_HARTS;
}

static uint32_t npu_default_role(uint32_t hart)
{
#if defined(SOC_AN7552)
    if (hart == 0u)
        return NPU_ROLE_SUPERVISOR;
    return NPU_WIFI_PROFILE ? NPU_ROLE_WFO_RX : NPU_ROLE_TUNNEL;
#elif defined(SOC_AN7583)
    switch (hart) {
    case 0u: return NPU_ROLE_SUPERVISOR;
    case 1u: return NPU_WIFI_PROFILE ? NPU_ROLE_WFO_RX : NPU_ROLE_DPI;
    case 2u: return NPU_WIFI_PROFILE ? NPU_ROLE_WFO_TX : NPU_ROLE_TUNNEL_DECAP;
    case 3u: return NPU_ROLE_DBA;
    case 4u: return NPU_ROLE_TUNNEL;
    case 5u: return NPU_ROLE_M2U;
    default: return NPU_ROLE_IDLE;
    }
#else
#if defined(WIFI_MT7996)
    switch (hart) {
    case 0u: return NPU_ROLE_SUPERVISOR; /* Mailbox + TDMA TX-Done FIFO */
    case 1u: return NPU_ROLE_WFO_RX;     /* RRO / MSDU_PG 5-Ring Refill */
    case 2u: return NPU_ROLE_WFO_TX;     /* TX Fast (TDMA RX) + Slow Path */
    case 3u: return NPU_ROLE_WFO_RX;     /* HostADPT Slow-Path Bridge */
    case 4u: return NPU_ROLE_WFO_TX;     /* TXFREE v3 Token Recycler */
    case 5u: return NPU_ROLE_WFO_RX;     /* RRO ind_cmd Part 2 -> TDMA TX */
    case 6u: return NPU_ROLE_WFO_RX;     /* RRO ind_cmd Part 1 -> addr_elem */
    case 7u: return NPU_ROLE_TUNNEL;     /* NPU Bridge Tunnel + TR-471 */
    default: return NPU_ROLE_IDLE;
    }
#else
    switch (hart) {
    case 0u: return NPU_ROLE_SUPERVISOR;
    case 1u: return NPU_WIFI_PROFILE ? NPU_ROLE_WFO_RX : NPU_ROLE_DPI;
    case 2u: return NPU_WIFI_PROFILE ? NPU_ROLE_WFO_TX : NPU_ROLE_TUNNEL_DECAP;
    case 3u: return NPU_WIFI_PROFILE ? NPU_ROLE_DPI : NPU_ROLE_SQM_DL;
    case 4u: return NPU_ROLE_DBA;
    case 5u: return NPU_ROLE_TUNNEL;
    case 6u: return NPU_ROLE_M2U;
    case 7u: return NPU_ROLE_SQM;
    default: return NPU_ROLE_IDLE;
    }
#endif
#endif
}

#if !defined(SOC_AN7552)
static uint32_t npu_lowest_role_hart(uint32_t role)
{
    uint32_t h;

    for (h = 0; h < NPU_ACTIVE_HARTS; h++) {
        if (npu_sched_hart_has_role(h, role))
            return h;
    }
    return NPU_HARTS_MAX;
}
#endif

int npu_pkt_emit_cookie(uint32_t hart_id, const struct npu_pkt_desc *pkt,
                        uint32_t cookie)
{
    uint32_t i;

    if (!pkt || hart_id >= NPU_HARTS_MAX)
        return -1;
    for (i = 0; i < NPU_PKT_OUT_DEPTH; i++) {
        volatile struct npu_pkt_out *slot = &npu_sh.pkt_out[hart_id][i];

        if (slot->flags & NPU_PKTOUT_F_VALID)
            continue;
        slot->cookie = cookie;
        slot->data_ptr = (uint32_t)(uintptr_t)pkt->data;
        slot->len = pkt->len;
        slot->seq = ++g_hart_local[hart_id].out_seq;
        slot->src_fport = pkt->src_fport;
        slot->dst_fport = pkt->dst_fport;
        slot->channel = pkt->channel;
        slot->qid = pkt->qid;
        slot->stag_or_gem = pkt->stag_or_gem;
        slot->tunnel_id = pkt->tunnel_id;
        npu_fence_rw_w();
        slot->flags = NPU_PKTOUT_F_VALID;
        npu_fence_rw_rw();
        return 0;
    }
    return -1;
}

void npu_pkt_emit(uint32_t hart_id, const struct npu_pkt_desc *pkt)
{
    if (npu_pkt_emit_cookie(hart_id, pkt, 0u) != 0)
        npu_printf("[OpenNPU] Hart %u pkt_out ring full\n", hart_id);
}

static int npu_dispatch_mbox(uint32_t hart, uint32_t func, void *slot, uint16_t len)
{
    uint32_t i;
    int found = 0;

    if (func == AIROHA_MFUNC_NOTIFY)
        return npu_notify_handle(hart, slot, len);
    if (func == AIROHA_MFUNC_SCHED)
        return npu_sched_handle_mbox(hart, slot, len);
    if (func == AIROHA_MFUNC_TCN)
        return npu_tcn_handle_mbox(hart, slot, len);
    for (i = 0; i < g_hart_local[hart].app_count; i++) {
        const struct npu_hart_app *app = g_hart_local[hart].apps[i];
        int rc;

        if (!app || app->mbox_func_id != func || !app->on_mbox)
            continue;
        rc = app->on_mbox(hart, slot, len);
        if (rc != NPU_RPC_ENOTSUP)
            return rc;
        found = 1;
    }
    (void)found;
    return NPU_RPC_ENOTSUP;
}

static void npu_notify_enqueue(uint32_t hart, uint32_t arg, uint32_t len)
{
    volatile struct npu_notify_q *q = &npu_sh.notify_q[hart];
    uint32_t tail = q->tail;
    uint32_t head = q->head;
    uint32_t idx;

    if ((tail - head) >= 4u) {
        npu_sh.notify_dropped[hart]++;
        return;
    }
    idx = tail & 3u;
    q->entries[idx].arg = arg;
    q->entries[idx].len = len;
    npu_fence_rw_w();
    q->tail = tail + 1u;
    npu_fence_rw_rw();
}

/* Hart 0 is the only writer of MBQ8; drains per-hart completion queues. */
static int npu_notify_drain(void)
{
    uintptr_t base = AIROHA_NPU_MBOX_BASE;
    uint32_t src;
    int drained = 0;

    for (src = 0; src < NPU_ACTIVE_HARTS; src++) {
        volatile struct npu_notify_q *q = &npu_sh.notify_q[src];

        while (q->head != q->tail) {
            uint32_t idx = q->head & 3u;
            uint32_t arg = q->entries[idx].arg;
            uint32_t len = q->entries[idx].len;
            uint32_t seq;
            uint32_t spins = NPU_NOTIFY_ACK_SPINS;
            int acked = 0;

            drained = 1;
            npu_fence_r_rw();
            npu_mmio_w32(base + AIROHA_NPU_MBQ_CTRL0(8u), src);
            npu_mmio_w32(base + AIROHA_NPU_MBQ_CTRL1(8u), len);
            npu_mmio_w32(base + AIROHA_NPU_MBQ_CTRL3(8u), arg & ~0x0002u);
            seq = npu_mmio_r32(base + AIROHA_NPU_MBQ_CTRL2(8u));
            npu_fence_rw_io();
            npu_mmio_w32(base + AIROHA_NPU_MBQ_CTRL2(8u), seq + 1u);
            while (spins--) {
                if (npu_mmio_r32(base + AIROHA_NPU_MBQ_CTRL3(8u)) & 0x0002u) {
                    acked = 1;
                    break;
                }
            }
            if (acked)
                npu_sh.mbox_notify_cnt[src]++;
            else
                npu_sh.notify_dropped[src]++;
            q->head = q->head + 1u;
            npu_fence_rw_rw();
        }
    }
    return drained;
}

static int npu_dispatch_compat_mbox(uint32_t func, void *buf, uint16_t len)
{
    npu_sh.std_mbox_rx_cnt++;
    switch (func) {
    case 0u: /* Mainline NPU_FUNC_WIFI */
        return npu_compat_wifi_mbox(buf, len);
    case 5u: /* Mainline NPU_FUNC_PPE */
        npu_sh.ppe_compat_cmds++;
        return npu_ppe_compat_mbox(buf, len);
    case 1u: /* Mainline NPU_FUNC_TUNNEL */
    case 2u: /* Mainline NPU_FUNC_NOTIFY */
    case 3u: /* Mainline NPU_FUNC_DBA */
    case 4u: /* Mainline NPU_FUNC_TR471 */
        return NPU_RPC_OK;
    default:
        return NPU_RPC_FAIL;
    }
}

NPU_HOT static int npu_poll_mbox(uint32_t hart)
{
    uintptr_t base = AIROHA_NPU_MBOX_BASE;
    uint32_t sts = npu_mmio_r32(base + AIROHA_NPU_MBOX_INTR_STS);
    uint32_t paddr;
    uint32_t len;
    uint32_t seq;
    uint32_t argraw;
    uint32_t func;
    uint32_t rc;
    union airoha_npu_mbox_arg arg;
    uintptr_t ptr;
    uint32_t reply;

    if ((sts & (1u << hart)) == 0u)
        return 0;
    npu_mmio_w32(base + AIROHA_NPU_MBOX_INTR_STS, 1u << hart);

    paddr = npu_mmio_r32(base + AIROHA_NPU_MBQ_CTRL0(hart));
    len = npu_mmio_r32(base + AIROHA_NPU_MBQ_CTRL1(hart));
    seq = npu_mmio_r32(base + AIROHA_NPU_MBQ_CTRL2(hart));
    argraw = npu_mmio_r32(base + AIROHA_NPU_MBQ_CTRL3(hart)) & 0xFFFFu;

    /*
     * Dual-ABI dispatch via MBQ_CTRL3 bit 5 (static_buff):
     *  - Bit 5 == 0: Mainline Linux airoha_npu.c / mt76 / airoha_eth.c
     *                (handle CTRL2-before-CTRL3 doorbell race when DONE==1,
     *                 never overwrite offset +8, status 1=OK / 0=ERR)
     *  - Bit 5 == 1: OpenNPU native RPC (256B airoha_npu_mbox_slot)
     */
    if ((argraw & 0x0020u) == 0u) {
        uint32_t race_spins = 2000u;

        while ((argraw & 0x0002u) != 0u && race_spins-- > 0u)
            argraw = npu_mmio_r32(base + AIROHA_NPU_MBQ_CTRL3(hart)) & 0xFFFFu;
    }

    arg.raw = (uint16_t)argraw;
    /* Verified AN7581 silicon & mainline MBOX_MSG_FUNC_ID = bits [14:11]. */
    func = arg.bits.func_id;
    npu_sh.mbox_rx_cnt[hart]++;
    npu_sh.last_func[hart] = func;
    npu_sh.last_status[hart] = seq;

    if (!arg.bits.static_buff) {
        rc = NPU_RPC_FAIL;
        if (paddr != 0u && (paddr & 3u) == 0u && len <= 256u &&
            paddr <= 0xBFFFFF00u &&
            !(paddr >= 0x09000000u && paddr < 0x1e800000u) &&
            !(paddr >= 0x1ea00000u && paddr < 0x80000000u)) {
            ptr = NPU_HOST_DMA_XLAT(paddr);
            npu_fence_r_rw();
            rc = (uint32_t)npu_dispatch_compat_mbox(func, (void *)ptr,
                                                    (uint16_t)len);
            npu_fence_rw_io();
        }
        npu_sh.last_status[hart] = seq;
        reply = (argraw & ~0x001Eu) | (((rc == NPU_RPC_OK) ? 1u : 0u) << 2);
        if (arg.bits.block_mode) {
            reply |= 0x0002u;
            npu_mmio_w32(base + AIROHA_NPU_MBQ_CTRL3(hart), reply);
        } else {
            npu_notify_enqueue(hart, reply & ~0x0002u, len);
        }
        return 1;
    }

    rc = NPU_RPC_EINVAL;
    if (paddr == 0u || (paddr & 0xFFu) != 0u || len > 256u ||
        paddr > (UINT32_MAX - 255u) ||
        (paddr >= 0x09000000u && paddr < 0x1e800000u) ||
        (paddr >= 0x1ea00000u && paddr < 0x80000000u)) {
        /* Reject unaligned, zero, overflowing, or MMIO mailbox addresses. */
    } else {
        ptr = NPU_HOST_DMA_XLAT(paddr);
        npu_dcache_inv_range(ptr, 256u);
        npu_fence_r_rw();
        rc = npu_dispatch_mbox(hart, func, (void *)ptr, (uint16_t)len);
        ((struct airoha_npu_mbox_slot *)ptr)->status_code = (uint32_t)rc;
        npu_fence_rw_w();
        npu_dcache_clean_inv_range(ptr, 256u);
        npu_fence_rw_io();
    }
    npu_sh.last_status[hart] = seq;
    reply = (argraw & ~0x001Eu) | (((uint32_t)rc & 7u) << 2);
    if (arg.bits.block_mode) {
        reply |= 0x0002u;
        npu_mmio_w32(base + AIROHA_NPU_MBQ_CTRL3(hart), reply);
    } else {
        /* Notification semantics: status is delivered through MBQ8. */
        npu_notify_enqueue(hart, reply & ~0x0002u, len);
    }
    return 1;
}


/*
 * PSE FP_NPU (Port 6) / NPUv2 HOSTADPT (0x1ec0d000) DMA RX ring poller.
 * Ring 0 (+0x180) feeds the tunnel hart; Ring 1 (+0x190) feeds the M2U/SQM
 * hart (on 2-hart AN7552, Hart 1 polls both rings without cross-hart races).
 */
#define NPU_HOSTADPT_BASE        0x1EC0D000u
#define NPU_HOSTADPT_RX_BASE(r)  (0x0180u + ((r) * 0x10u))
#define NPU_HOSTADPT_RX_CNT(r)   (0x0184u + ((r) * 0x10u))
#define NPU_HOSTADPT_RX_DMA(r)   (0x0188u + ((r) * 0x10u))
#define NPU_HOSTADPT_RX_CPU(r)   (0x018Cu + ((r) * 0x10u))
#define NPU_HOSTADPT_DSCP_BYTES  24u
#define NPU_HOSTADPT_BUDGET      8u
#define NPU_HOSTADPT_HEADROOM    128u
#define NPU_HOSTADPT_MAX_FRAME   3500u

struct npu_hostadpt_rx_dscp {
    uint32_t pkt_ctrl;
    uint32_t pkt_info;
    uint32_t vend_spec;
    uint32_t pkt_addr;
    uint32_t skb_lo;
    uint32_t skb_hi;
};

static int npu_paddr_is_dram_or_shmem(uint32_t paddr, uint32_t span)
{
    if (paddr < NPU_HOSTADPT_HEADROOM || paddr > (UINT32_MAX - span))
        return 0;
    if ((paddr >= 0x1E800000u && (paddr + span) <= 0x1E910000u) ||
        (paddr >= 0x3E800000u && (paddr + span) <= 0x3E910000u))
        return 1;
    if (paddr >= 0x40000000u && paddr < 0x80000000u)
        return 1;
    if (paddr >= 0x09000000u && paddr < 0x80000000u)
        return 0;
    return 1;
}

/*
 * Zero-copy NPU Bridge (0x1ec12000) ingress poller:
 *   Ch 1 (LAN) & Ch 2 (WAN) -> SQM / RFC 9332 DualPI2 L4S ECN inline marking
 *   Ch 3 (FRAG)             -> Hardware-assisted IPv4/IPv6 fragmentation (E4)
 */
NPU_HOT static int npu_poll_bridge_ch(uint32_t hart, uint32_t ch)
{
    struct npu_bridge_desc bd;
    uint32_t budget = 16u;
    int processed = 0;

    if (ch >= NPU_BRIDGE_MAX_CH)
        return 0;

    while (budget-- && npu_bridge_rx_poll(ch, &bd)) {
        processed = 1;
        if (bd.pkt_len > 0u && bd.pkt_len <= NPU_HOSTADPT_MAX_FRAME &&
            npu_paddr_is_dram_or_shmem(bd.pkt_paddr, bd.pkt_len)) {
            struct npu_pkt_desc pkt;

            pkt.data = (uint8_t *)NPU_HOST_DMA_XLAT(bd.pkt_paddr);
            pkt.len = bd.pkt_len;
            pkt.src_fport = (uint8_t)((bd.meta0 >> 21) & 0x1Fu);
            pkt.dst_fport = (uint8_t)((bd.meta0 >> 16) & 0x1Fu);
            pkt.stag_or_gem = (uint16_t)(bd.meta1 & 0xFFFFu);
            pkt.tunnel_id = (uint8_t)((bd.meta1 >> 16) & 0xFFu);
            pkt.channel = (uint8_t)ch;
            pkt.qid = (uint8_t)((bd.meta1 >> 29) & 0x07u);

            if (npu_dispatch_packet(g_hart_local[hart].apps,
                                    g_hart_local[hart].app_count,
                                    hart, &pkt) == NPU_RPC_OK) {
                bd.pkt_len = pkt.len;
                npu_bridge_tx_submit(&bd);
            }
        }
    }
    return processed;
}

NPU_HOT static int npu_poll_hostadpt_ring(uint32_t hart, uint32_t ring)
{
    uintptr_t hbase = NPU_HOSTADPT_BASE;
    uint32_t ring_paddr = npu_mmio_r32(hbase + NPU_HOSTADPT_RX_BASE(ring));
    uint32_t max_cnt;
    uint32_t dma_idx;
    uint32_t cpu_idx;
    uint32_t budget = NPU_HOSTADPT_BUDGET;
    int processed = 0;

    if (ring_paddr == 0u || (ring_paddr & 0x3u) != 0u)
        return 0;
    max_cnt = npu_mmio_r32(hbase + NPU_HOSTADPT_RX_CNT(ring));
    if (max_cnt == 0u || max_cnt > 4096u)
        return 0;
    if (!npu_paddr_is_dram_or_shmem(ring_paddr, max_cnt * NPU_HOSTADPT_DSCP_BYTES))
        return 0;

    dma_idx = npu_mmio_r32(hbase + NPU_HOSTADPT_RX_DMA(ring));
    cpu_idx = npu_mmio_r32(hbase + NPU_HOSTADPT_RX_CPU(ring));
    if (dma_idx >= max_cnt || cpu_idx >= max_cnt)
        return 0;

    while (budget--) {
        uint32_t next_idx = (cpu_idx + 1u) % max_cnt;
        uintptr_t dptr;
        volatile struct npu_hostadpt_rx_dscp *d;
        uint32_t ctrl, info, vend, paddr, plen;

        if (next_idx == dma_idx)
            break;

        dptr = NPU_HOST_DMA_XLAT(ring_paddr + (next_idx * NPU_HOSTADPT_DSCP_BYTES));
        npu_dcache_inv_range(dptr, NPU_HOSTADPT_DSCP_BYTES);
        npu_fence_r_rw();
        d = (volatile struct npu_hostadpt_rx_dscp *)dptr;

        ctrl = d->pkt_ctrl;
        if ((ctrl & 1u) == 0u)
            break;

        processed = 1;
        plen = (ctrl >> 1) & 0x3FFFu;
        info = d->pkt_info;
        vend = d->vend_spec;
        paddr = d->pkt_addr;

        if (plen > 0u && plen <= NPU_HOSTADPT_MAX_FRAME &&
            paddr >= NPU_HOSTADPT_HEADROOM &&
            npu_paddr_is_dram_or_shmem(paddr - NPU_HOSTADPT_HEADROOM,
                                       plen + NPU_HOSTADPT_HEADROOM)) {
            uintptr_t bptr = NPU_HOST_DMA_XLAT(paddr);
            uint8_t *orig_data = (uint8_t *)bptr;
            struct npu_pkt_desc pkt;
            int rc;

            npu_dcache_inv_range(bptr - NPU_HOSTADPT_HEADROOM,
                                 plen + NPU_HOSTADPT_HEADROOM);
            npu_fence_r_rw();

            pkt.data = orig_data;
            pkt.len = (uint16_t)plen;
            pkt.src_fport = (uint8_t)((info >> 21) & 0x1Fu);
            pkt.dst_fport = (uint8_t)((info >> 16) & 0x1Fu);
            pkt.stag_or_gem = (uint16_t)(vend & 0xFFFFu);
            pkt.tunnel_id = (uint8_t)((vend >> 16) & 0xFFu);
            pkt.channel = (uint8_t)((vend >> 24) & 0x1Fu);
            pkt.qid = (uint8_t)((vend >> 29) & 0x07u);

            rc = npu_dispatch_packet(g_hart_local[hart].apps,
                                     g_hart_local[hart].app_count,
                                     hart, &pkt);
            if (rc == NPU_RPC_OK) {
                npu_dcache_clean_inv_range((uintptr_t)pkt.data, pkt.len);
                /* Emit in-place tunnel transforms onto pkt_out egress ring. */
                if (pkt.data != orig_data || pkt.len != (uint16_t)plen)
                    npu_pkt_emit(hart, &pkt);
            }
        }

        d->pkt_ctrl = ctrl & ~1u;
        npu_fence_rw_w();
        npu_dcache_clean_inv_range(dptr, NPU_HOSTADPT_DSCP_BYTES);
        npu_fence_rw_io();
        cpu_idx = next_idx;
        npu_mmio_w32(hbase + NPU_HOSTADPT_RX_CPU(ring), cpu_idx);
    }
    return processed;
}

NPU_HOT static int npu_poll_packets(uint32_t hart)
{
#if defined(SOC_AN7552)
    if (hart == 1u) {
        int r0 = npu_poll_hostadpt_ring(hart, 0u);
        int r1 = npu_poll_hostadpt_ring(hart, 1u);
        int b1 = npu_poll_bridge_ch(hart, NPU_BRIDGE_CH_LAN_L4S);

        return (r0 || r1 || b1) ? 1 : 0;
    }
#else
    {
        int did = 0;

        int wfo_hostadpt = npu_wfo_hw_owns_hostadpt();

        if (hart == npu_lowest_role_hart(NPU_ROLE_TUNNEL)) {
            if (!wfo_hostadpt && npu_poll_hostadpt_ring(hart, 0u))
                did = 1;
            if (npu_poll_bridge_ch(hart, NPU_BRIDGE_CH_FRAG))
                did = 1;
        }
        if (hart == npu_lowest_role_hart(NPU_ROLE_SQM_DL)) {
            if (npu_poll_bridge_ch(hart, NPU_BRIDGE_CH_LAN_L4S))
                did = 1;
        }
        if (hart == npu_lowest_role_hart(NPU_ROLE_SQM)) {
            if (npu_poll_bridge_ch(hart, NPU_BRIDGE_CH_WAN_L4S))
                did = 1;
            if (!wfo_hostadpt &&
                npu_lowest_role_hart(NPU_ROLE_M2U) == NPU_HARTS_MAX &&
                npu_poll_hostadpt_ring(hart, 1u))
                did = 1;
        }
        if (hart == npu_lowest_role_hart(NPU_ROLE_M2U)) {
            if (!wfo_hostadpt && npu_poll_hostadpt_ring(hart, 1u))
                did = 1;
        }
        return did;
    }
#endif
    return 0;
}

static int npu_app_matches_role(const struct npu_hart_app *app, uint32_t hart,
                                uint32_t role)
{
    uint32_t func = app->mbox_func_id;

    switch (role) {
    case NPU_ROLE_IDLE:
        return 0;
    case NPU_ROLE_SUPERVISOR:
        return func == AIROHA_MFUNC_NOTIFY ||
               (hart == 0u && NPU_WIFI_PROFILE == 0u &&
                func == AIROHA_MFUNC_WIFI);
    case NPU_ROLE_WFO_RX:
        return func == AIROHA_MFUNC_WIFI &&
               (NPU_WIFI_PROFILE == 0u || app->preferred_hart == 1u);
    case NPU_ROLE_WFO_TX:
        return func == AIROHA_MFUNC_WIFI &&
               (NPU_WIFI_PROFILE == 0u || app->preferred_hart == 2u);
    case NPU_ROLE_DBA:
        return func == AIROHA_MFUNC_DBA;
    case NPU_ROLE_TUNNEL:
    case NPU_ROLE_TUNNEL_DECAP:
        return func == AIROHA_MFUNC_TUNNEL;
    case NPU_ROLE_M2U:
#if defined(SOC_AN7583)
        if (hart == 5u && func == AIROHA_MFUNC_SQM) {
            uint32_t h;

            for (h = 0; h < NPU_ACTIVE_HARTS; h++) {
                if (h != hart &&
                    (npu_sh.role_id[h] == NPU_ROLE_SQM ||
                     npu_sh.role_id[h] == NPU_ROLE_SQM_DL))
                    return 0;
            }
            return 1;
        }
#endif
        return func == AIROHA_MFUNC_M2U;
    case NPU_ROLE_SQM:
    case NPU_ROLE_SQM_DL:
        return func == AIROHA_MFUNC_SQM;
    case NPU_ROLE_TR471:
        return func == AIROHA_MFUNC_TR471;
    case NPU_ROLE_DPI:
        return func == AIROHA_MFUNC_DPI;
    default:
        return 0;
    }
}

static uint32_t npu_primary_role_from_mask(uint32_t role_mask)
{
    uint32_t r;

    for (r = 1u; r <= NPU_ROLE_MAX; r++) {
        if (role_mask & (1u << r))
            return r;
    }
    return NPU_ROLE_IDLE;
}

static int npu_app_matches_mask(const struct npu_hart_app *app, uint32_t hart,
                                uint32_t role_mask)
{
    uint32_t r;

    for (r = 1u; r <= NPU_ROLE_MAX; r++) {
        if ((role_mask & (1u << r)) == 0u)
            continue;
        if (npu_app_matches_role(app, hart, r))
            return 1;
    }
    return 0;
}

void npu_rebind_hart_role_mask(uint32_t hart, uint32_t role_mask)
{
    const struct npu_hart_app *const *p;
    uint32_t count = 0;
    uint32_t i;
    uint32_t valid_bits = ((1u << (NPU_ROLE_MAX + 1u)) - 1u) & ~1u;
    uint32_t primary_role;
#if defined(SOC_AN7552)
    int boot_multi = 0;
#endif

    if (hart >= NPU_ACTIVE_HARTS)
        return;
    role_mask &= valid_bits;
    primary_role = npu_primary_role_from_mask(role_mask);

    /* Idempotent rebind to the exact same role_mask preserves synced rules/state. */
    if (g_hart_local[hart].booted && npu_sched_get_role_mask(hart) == role_mask &&
        npu_sh.role_id[hart] == primary_role)
        return;
#if defined(SOC_AN7552)
    if (!g_hart_local[hart].booted && primary_role == npu_default_role(hart)) {
        boot_multi = 1;
        if (hart == 0u) {
            role_mask = (1u << NPU_ROLE_SUPERVISOR) | (1u << NPU_ROLE_DBA);
        } else {
            role_mask = (1u << NPU_ROLE_TUNNEL) | (1u << NPU_ROLE_M2U) |
                        (1u << NPU_ROLE_SQM) | (1u << NPU_ROLE_DPI) |
                        (NPU_WIFI_PROFILE ? (1u << NPU_ROLE_WFO_RX) : 0u);
        }
        primary_role = npu_default_role(hart);
    }
#endif
    g_hart_local[hart].booted = 1u;
    for (p = __npu_apps_start; p < __npu_apps_end; p++) {
        const struct npu_hart_app *app = *p;
        int match;

        if (!app)
            continue;
#if defined(SOC_AN7552)
        if (boot_multi) {
            uint32_t f = app->mbox_func_id;

            if (hart == 0u) {
                match = (f == AIROHA_MFUNC_NOTIFY ||
                         f == AIROHA_MFUNC_DBA ||
                         (NPU_WIFI_PROFILE == 0u && f == AIROHA_MFUNC_WIFI));
            } else {
                match = (f == AIROHA_MFUNC_TUNNEL ||
                         f == AIROHA_MFUNC_M2U ||
                         f == AIROHA_MFUNC_SQM ||
                         f == AIROHA_MFUNC_DPI ||
                         (NPU_WIFI_PROFILE != 0u && f == AIROHA_MFUNC_WIFI));
            }
        } else {
            match = npu_app_matches_mask(app, hart, role_mask);
        }
#else
        match = npu_app_matches_mask(app, hart, role_mask);
#endif
        if (!match)
            continue;
        if (count >= NPU_MAX_APPS_PER_HART) {
            npu_printf("[OpenNPU] Hart %u app table full\n", hart);
            continue;
        }
        g_hart_local[hart].apps[count++] = app;
    }
    npu_sh.role_id[hart] = primary_role;
    npu_sched_note_role_mask(hart, role_mask);
    g_hart_local[hart].app_count = (uint8_t)count;
    npu_sh.apps_count[hart] = count;
    npu_fence_rw_rw();
    for (i = 0; i < count; i++) {
        const struct npu_hart_app *app = g_hart_local[hart].apps[i];

        if (app->init) {
            int rc = app->init(hart);

            if (rc != NPU_RPC_OK)
                npu_printf("[OpenNPU] Hart %u app %s init rc=%d\n",
                           hart, app->name ? app->name : "?", rc);
        }
    }
}

void npu_rebind_hart_role(uint32_t hart, uint32_t role)
{
    uint32_t mask = (role != NPU_ROLE_IDLE && role <= NPU_ROLE_MAX) ?
                    (1u << role) : 0u;

    npu_rebind_hart_role_mask(hart, mask);
}

void npu_hart_main(uint32_t hart)
{
    uint32_t hb = npu_sh.hart_heartbeat[hart];

    if (hart >= NPU_ACTIVE_HARTS) {
        for (;;)
            __asm__ volatile("wfi");
    }

    if (hart == 0u) {
        /* Telemetry only: never write the System SCU reset register. */
        uint32_t cid = npu_mmio_r32(AIROHA_SCU_BASE + AIROHA_SCU_CHIP_ID_REG);
        uint32_t var = npu_mmio_r32(AIROHA_SCU_BASE + AIROHA_SCU_VARIANT_REG);

        npu_l2c_sram_enable();
        npu_set_cpu_mhz(npu_detect_pll_mhz());
        npu_sh.chip_family = cid >> 16;
        npu_sh.chip_rev = ((var >> 3) & 0x10u) | (var & 0x0Fu);
        npu_sh.magic = NPU_SHMEM_MAGIC;
        npu_sh.abi_version = NPU_SHMEM_ABI_VERSION;
        npu_sh.active_harts = NPU_ACTIVE_HARTS;
        npu_sh.wifi_profile = NPU_WIFI_PROFILE;
        npu_sh.cpu_mhz = npu_cpu_mhz();
#if defined(SOC_AN7581)
        npu_sh.l2c_sram_kb = 256u;
        npu_sh.sram_total_kb = 768u; /* 480 Main + 256 L2C + 32 DSRAM */
        npu_sh.hw_caps = NPU_HWCAP_L2C_SRAM | NPU_HWCAP_GDMA |
                         NPU_HWCAP_HW_MUTEX_V2 | NPU_HWCAP_DUAL_ABI |
                         NPU_HWCAP_PPE_COMPAT | NPU_HWCAP_SCHED_POOL |
                         NPU_HWCAP_TCN_Q16;
#else
        npu_sh.l2c_sram_kb = 0u;
        npu_sh.sram_total_kb = 288u;
        npu_sh.hw_caps = NPU_HWCAP_HW_MUTEX_V2 | NPU_HWCAP_DUAL_ABI |
                         NPU_HWCAP_PPE_COMPAT | NPU_HWCAP_SCHED_POOL |
                         NPU_HWCAP_TCN_Q16;
#endif
        npu_sh.wfo_compat_ver = npu_wfo_hw_compat_ver();
        if (npu_sh.wfo_compat_ver != 0u)
            npu_sh.hw_caps |= NPU_HWCAP_MT7996_WFO;
        npu_printf("[OpenNPU] %s/%s harts=%u clk=%uMHz sram=%uKiB chip_id=0x%08x variant=0x%08x\n",
                   "SOC", NPU_WIFI_NAME, NPU_ACTIVE_HARTS, npu_cpu_mhz(),
                   npu_sh.sram_total_kb, cid, var);
        npu_sched_init(NPU_ACTIVE_HARTS);
        npu_tcn_app_init();
        npu_wfo_hw_boot_init();
        npu_wfo_hw_publish_telem(&npu_sh.wfo_region[NPU_SHMEM_OFF_WFO_CTRL - NPU_SHMEM_OFF_WFO_SITES]);
    }

    npu_rebind_hart_role(hart, npu_default_role(hart));
    npu_printf("[OpenNPU] Hart %u ready\n", hart);
    if (hart == 0u) {
        npu_sh.ready_mask = 1u;
        npu_fence_rw_io();
        npu_mmio_w32(AIROHA_NPU_MBOX_BASE +
                     AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_READY_MAGIC),
                     AIROHA_NPU_READY_MAGIC);
    }

    npu_sh.busy_pct_x10[hart] = 0u;
    npu_sh.busy_cycles_last[hart] = 0u;
    npu_sh.total_cycles_last[hart] = 0u;
    {
        uint32_t win_start = npu_rdmcycle();
        uint32_t busy_cyc = 0u;

        for (;;) {
            struct npu_hart_local *hl = &g_hart_local[hart];
            uint32_t t0, t1, now_cyc, elapsed, win_target;
            uint32_t i;
            int did_work;

            hb++;
            npu_sh.hart_heartbeat[hart] = hb;

            t0 = npu_rdmcycle();
            did_work = npu_poll_mbox(hart);
            t1 = npu_rdmcycle();
            if (did_work)
                busy_cyc += (t1 - t0);

            t0 = npu_rdmcycle();
            did_work = npu_poll_packets(hart);
            t1 = npu_rdmcycle();
            if (did_work)
                busy_cyc += (t1 - t0);

            t0 = npu_rdmcycle();
            did_work = npu_wfo_hw_poll_hart(hart);
            t1 = npu_rdmcycle();
            if (did_work)
                busy_cyc += (t1 - t0);

            if (hart == 0u) {
                t0 = npu_rdmcycle();
                did_work = npu_notify_drain();
                npu_sched_pump_spill();
                t1 = npu_rdmcycle();
                if (did_work)
                    busy_cyc += (t1 - t0);
            }

            t0 = npu_rdmcycle();
            did_work = npu_sched_poll_hart(hart);
            t1 = npu_rdmcycle();
            if (did_work)
                busy_cyc += (t1 - t0);

            for (i = 0; i < hl->app_count; i++) {
                const struct npu_hart_app *app = hl->apps[i];

                if (app && app->poll_tick) {
                    hl->tick_busy = 0u;
                    t0 = npu_rdmcycle();
                    app->poll_tick(hart);
                    t1 = npu_rdmcycle();
                    if (hl->tick_busy)
                        busy_cyc += (t1 - t0);
                }
            }

            now_cyc = npu_rdmcycle();
            win_target = npu_cpu_mhz() * 200000u;
            elapsed = now_cyc - win_start;
            if (elapsed >= win_target) {
                uint32_t pct_x10 = (uint32_t)(((uint64_t)busy_cyc * 1000u) /
                                              (uint64_t)elapsed);

                if (pct_x10 > 1000u)
                    pct_x10 = 1000u;
                npu_sh.busy_pct_x10[hart] = pct_x10;
                npu_sh.busy_cycles_last[hart] = busy_cyc;
                npu_sh.total_cycles_last[hart] = elapsed;
                if (hart == 0u)
                    npu_wfo_hw_publish_telem(&npu_sh.wfo_region[NPU_SHMEM_OFF_WFO_CTRL - NPU_SHMEM_OFF_WFO_SITES]);
                win_start = now_cyc;
                busy_cyc = 0u;
            }
        }
    }
}

void npu_trap_handler(uint32_t cause, uint32_t epc, uint32_t tval)
{
    uint32_t hart = npu_hartid();

    (void)tval;
    npu_sh.traps[hart]++;
    npu_sh.last_mcause[hart] = cause;
    npu_sh.last_mepc[hart] = epc;
    npu_printf("[OpenNPU] Hart %u trap mcause=0x%08x mepc=0x%08x\n",
               hart, cause, epc);
    for (;;)
        __asm__ volatile("wfi");
}
