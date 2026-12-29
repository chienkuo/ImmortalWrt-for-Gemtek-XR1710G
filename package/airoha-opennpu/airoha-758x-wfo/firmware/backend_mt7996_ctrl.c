/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room MT7996 (BE19000 / Eagle HW-RRO v3.0) Mainline Mailbox Control
 * Plane (NPU_FUNC_WIFI = 0, Bit 5 == 0) and 8-Hart Pipeline Dispatcher.
 *
 * Implements all 14 SET_WAIT and 3 GET_WAIT commands invoked by upstream
 * OpenWrt mt76 + naoki66 XR1710G patches, integrates with OpenNPU's weak
 * boot/poll/mailbox hooks, and registers the Eagle WFO backend vtable.
 */
#include "mt7996_wfo_hw.h"
#include "airoha_wfo_backend.h"
#include "npu_app.h"
#ifndef WFO_MT7996_HOST_TEST
#include "npu_shared.h" /* NPU_SHMEM_BASE for the boot telemetry block */
#endif

#ifndef WFO_MT7996_HOST_TEST
extern uint8_t __sram_work_end[];
#endif

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static int wfo_handle_get_wait(struct wfo_wlan_mbox_data *msg, uint16_t len)
{
    uint32_t ifidx = wfo_wlan_ifindex(msg);
    uint32_t val = 0u;

    if (len < 12u)
        return NPU_RPC_FAIL;

    switch (msg->func_id) {
    case WLAN_GET_NPU_INFO:
        if (ifidx == 0u) {
            val = g_mt7996_wfo.tx_b0_cpu_idx;
        } else if (ifidx == 2u) {
            val = g_mt7996_wfo.tx_b2_cpu_idx;
        } else if (ifidx == 3u) {
            /* Safe stop handshake: 0 means all worker harts are idle/paused */
            uint32_t busy = 0u;
            uint32_t h;

            if (g_mt7996_wfo.rro_active || g_mt7996_wfo.tx_fast_active ||
                g_mt7996_wfo.slow_path_active || g_mt7996_wfo.txdone_active)
                busy = 1u;
            for (h = 1u; h <= 6u; h++) {
                if (!g_mt7996_wfo.hart_idle[h])
                    busy = 1u;
            }
            val = busy;
        } else {
            return NPU_RPC_FAIL;
        }
        wr_u32(msg->d, val);
        return NPU_RPC_OK;

    case WLAN_GET_RXDESC_BASE:
        if (!g_mt7996_wfo.sram_ready)
            return NPU_RPC_FAIL;
        switch (ifidx) {
        case 0u:
            val = wfo_sram_phys(wfo_rro_b0_ring());
            break;
        case 2u:
            val = wfo_sram_phys(wfo_rro_b2_ring());
            break;
        case 5u:
            /* Band 0 TX ring: pre-initialize DDONE=1 */
            mt7996_tx_init_ring(0u, g_mt7996_wfo.tx_b0_size);
            val = wfo_sram_phys(wfo_tx_b0_ring());
            break;
        case 7u:
            /* Band 2 TX ring: pre-initialize DDONE=1 */
            mt7996_tx_init_ring(1u, g_mt7996_wfo.tx_b2_size);
            val = wfo_sram_phys(wfo_tx_b2_ring());
            break;
        case 8u:
            val = wfo_sram_phys(wfo_ind_cmd_ring());
            break;
        case 10u:
            val = wfo_sram_phys(wfo_msdu_pg_ring(0u));
            break;
        case 11u:
            val = wfo_sram_phys(wfo_msdu_pg_ring(1u));
            break;
        case 12u:
            val = wfo_sram_phys(wfo_msdu_pg_ring(2u));
            break;
        default:
            return NPU_RPC_FAIL;
        }
        /*
         * r32: mt76 writes these bases straight into the WED/RRO queue
         * desc_base registers and the MT7996 consumes them as PCIe bus
         * master, so a DRAM-resident ring must leave the NPU in the
         * chip's bus view (PA - 0x80000000), exactly like the rx buffers
         * mt76 converts itself ("npu rx ring0 ... bus=").  Handing out
         * the raw PA is silicon-proven fatal once the stages stay up:
         * first ring DMA -> PCIe Completion Timeout storm -> chip wedge
         * -> firmware re-download timeout (r31 boot: T=78s, AER
         * [14c3:6899] CmpltTO).  Legacy main-SRAM placement
         * (< 0x80000000) is not PCIe reachable; leave as-is.
         */
        if (val >= 0x80000000u)
            val -= 0x80000000u;
        wr_u32(msg->d, val);
#ifndef WFO_MT7996_HOST_TEST
        /* r24 telemetry: last ring PA handed to the host (host view 0x1e903fcc) */
        ((volatile uint32_t *)(uintptr_t)(NPU_SHMEM_BASE + 0x3fc0u))[3] = val;
#endif
        return NPU_RPC_OK;

    case WLAN_GET_NPU_VERSION:
        /* Returns 1111 (0.1111) to trigger 16K HW token mode on naoki66/XR1710G */
        wr_u32(msg->d, MT7996_WFO_COMPAT_VERSION);
        return NPU_RPC_OK;

    default:
        return NPU_RPC_FAIL;
    }
}

static int wfo_handle_set_pcie_addr(uint32_t ifidx, uint32_t reg_pa)
{
    switch (ifidx) {
    case 0u:
        g_mt7996_wfo.pcie_rro_b0_reg = reg_pa;
        if (reg_pa && g_mt7996_wfo.rro_b0_size > 0u)
            wfo_hw_w32(reg_pa + 0x08u, g_mt7996_wfo.rro_b0_size - 1u);
#ifndef WFO_MT7996_HOST_TEST
        /* r27 telemetry: the chip register address mt76 handed us (host
         * view 0x1e903fd0) and what the ring-size write read back
         * (0x1e903fd4) -- proves whether the NPU can reach the chip BAR */
        {
            volatile uint32_t *wd = (volatile uint32_t *)(uintptr_t)
                (NPU_SHMEM_BASE + 0x3fc0u);
            wd[4] = reg_pa;
            if (reg_pa)
                wd[5] = wfo_hw_r32(reg_pa + 0x08u);
        }
#endif
        return NPU_RPC_OK;
    case 2u:
        g_mt7996_wfo.pcie_rro_b2_reg = reg_pa;
        if (reg_pa && g_mt7996_wfo.rro_b2_size > 0u)
            wfo_hw_w32(reg_pa + 0x08u, g_mt7996_wfo.rro_b2_size - 1u);
        return NPU_RPC_OK;
    case 5u:
        g_mt7996_wfo.pcie_msdu_pg_reg[0] = reg_pa;
        return NPU_RPC_OK;
    case 6u:
        g_mt7996_wfo.pcie_msdu_pg_reg[1] = reg_pa;
        return NPU_RPC_OK;
    case 7u:
        g_mt7996_wfo.pcie_msdu_pg_reg[2] = reg_pa;
        return NPU_RPC_OK;
    case 8u:
        g_mt7996_wfo.pcie_ind_cmd_reg = reg_pa;
        return NPU_RPC_OK;
    case 10u:
        g_mt7996_wfo.pcie_txfree_reg = reg_pa;
        return NPU_RPC_OK;
    case 15u:
        /* Bulk kick initial PCIe CPU_IDX for MSDU_PG(0..2), RRO_IND, TXFREE */
        if (g_mt7996_wfo.pcie_msdu_pg_reg[0] && g_mt7996_wfo.msdu_pg_size[0] > 0u)
            wfo_hw_w32(g_mt7996_wfo.pcie_msdu_pg_reg[0] + 0x08u,
                       g_mt7996_wfo.msdu_pg_size[0] - 1u);
        if (g_mt7996_wfo.pcie_msdu_pg_reg[1] && g_mt7996_wfo.msdu_pg_size[1] > 0u)
            wfo_hw_w32(g_mt7996_wfo.pcie_msdu_pg_reg[1] + 0x08u,
                       g_mt7996_wfo.msdu_pg_size[1] - 1u);
        if (g_mt7996_wfo.pcie_msdu_pg_reg[2] && g_mt7996_wfo.msdu_pg_size[2] > 0u)
            wfo_hw_w32(g_mt7996_wfo.pcie_msdu_pg_reg[2] + 0x08u,
                       g_mt7996_wfo.msdu_pg_size[2] - 1u);
        if (g_mt7996_wfo.pcie_ind_cmd_reg && g_mt7996_wfo.ind_cmd_size > 0u)
            wfo_hw_w32(g_mt7996_wfo.pcie_ind_cmd_reg + 0x08u,
                       g_mt7996_wfo.ind_cmd_size - 1u);
        if (g_mt7996_wfo.pcie_txfree_reg && g_mt7996_wfo.txfree_size > 0u)
            wfo_hw_w32(g_mt7996_wfo.pcie_txfree_reg + 0x08u,
                       g_mt7996_wfo.txfree_size - 1u);
        return NPU_RPC_OK;
    default:
        return NPU_RPC_FAIL;
    }
}

/* The host must never observe a ring-init failure (silicon-verified probe
 * aborts: "failed setting NPU wlan rx desc size").  SET_DESC can arrive
 * before the buffer pools/bases are usable, and eager fills may run short
 * of pool entries; anything not completed immediately is recorded in
 * ring_pend_mask and retried when bases land, and again before stage1/
 * stage2 release the RRO hardware to live traffic. */
static void wfo_ring_catchup(const char *why)
{
    uint8_t m = g_mt7996_wfo.ring_pend_mask;
    uint32_t b;

    if (m == 0u)
        return;
    if ((m & 0x01u) && g_mt7996_wfo.pkt_base_pa &&
        mt7996_rro_init_rx_ring(0u, g_mt7996_wfo.rro_b0_size) == 0)
        g_mt7996_wfo.ring_pend_mask &= (uint8_t)~0x01u;
    if ((m & 0x02u) && g_mt7996_wfo.pkt_base_pa &&
        mt7996_rro_init_rx_ring(1u, g_mt7996_wfo.rro_b2_size) == 0)
        g_mt7996_wfo.ring_pend_mask &= (uint8_t)~0x02u;
    for (b = 0u; b < 3u; b++) {
        uint8_t bit = (uint8_t)(0x04u << b);

        if ((m & bit) && g_mt7996_wfo.ba_base_pa &&
            g_mt7996_wfo.msdu_pg_size[b] != 0u &&
            mt7996_rro_init_msdu_pg_ring(b, g_mt7996_wfo.msdu_pg_size[b]) == 0)
            g_mt7996_wfo.ring_pend_mask &= (uint8_t)~bit;
    }
    if (g_mt7996_wfo.ring_pend_mask != m)
        npu_printf("[WFO] ring catchup %s: 0x%02x -> 0x%02x\n", why,
                   (unsigned int)m, (unsigned int)g_mt7996_wfo.ring_pend_mask);
}

static int wfo_handle_set_desc(uint32_t ifidx, uint32_t ring_size)
{
    switch (ifidx) {
    case 0u:
    case 2u:
    {
        uint32_t band = (ifidx == 2u) ? 1u : 0u;
        uint8_t bit = (uint8_t)(1u << band);

        if (band == 0u)
            g_mt7996_wfo.rro_b0_size = ring_size;
        else
            g_mt7996_wfo.rro_b2_size = ring_size;
        if (!g_mt7996_wfo.pkt_base_pa) {
            g_mt7996_wfo.ring_pend_mask |= bit;
            npu_printf("[WFO] SET_DESC(%u) deferred: no pkt base yet\n", ifidx);
        } else if (mt7996_rro_init_rx_ring(band, ring_size) != 0) {
            g_mt7996_wfo.ring_pend_mask |= bit;
            npu_printf("[WFO] SET_DESC(%u) deferred: rx pool short\n", ifidx);
        } else {
            g_mt7996_wfo.ring_pend_mask &= (uint8_t)~bit;
        }
        return NPU_RPC_OK;
    }
    case 5u:
    case 6u:
    case 7u:
    {
        uint32_t band = ifidx - 5u;
        uint8_t bit = (uint8_t)(0x04u << band);

        g_mt7996_wfo.msdu_pg_size[band] = ring_size;
        if (!g_mt7996_wfo.ba_base_pa) {
            g_mt7996_wfo.ring_pend_mask |= bit;
            npu_printf("[WFO] SET_DESC(%u) deferred: no ba base yet\n", ifidx);
        } else if (mt7996_rro_init_msdu_pg_ring(band, ring_size) != 0) {
            g_mt7996_wfo.ring_pend_mask |= bit;
            npu_printf("[WFO] SET_DESC(%u) deferred: pg pool short\n", ifidx);
        } else {
            g_mt7996_wfo.ring_pend_mask &= (uint8_t)~bit;
        }
        return NPU_RPC_OK;
    }
    case 8u:
        mt7996_rro_init_ind_cmd_ring(ring_size);
        return NPU_RPC_OK;
    case 10u:
        g_mt7996_wfo.txfree_size = ring_size ? ring_size : MT7996_WFO_TXFREE_DEF_DEPTH;
        if (g_mt7996_wfo.txfree_ring_pa)
            mt7996_txfree_init_ring(g_mt7996_wfo.txfree_size);
        return NPU_RPC_OK;
    default:
        npu_printf("[WFO] SET_DESC unknown ifidx=%u\n", ifidx);
        return NPU_RPC_FAIL;
    }
}

static int wfo_handle_inode_ctrl(uint32_t ifidx, const uint8_t *d, uint16_t len)
{
    uint32_t dir = (len >= 12u) ? rd_u32(d) : 0u;
    uint32_t addr = (len >= 16u) ? rd_u32(d + 4u) : 0u;

    /*
     * Wire format (silicon-proven r30, sha e052fbc4):
     *   hdr[3:0] = operation (mt76_npu_send_msg ifindex: START_STAGE1=2,
     *   START_STAGE2=7, STOP=4, RESET_POOLS=6), hdr[7:4] = SET,
     *   payload = operation args.  mt76_npu_send_msg(npu, op, func, val)
     *   ships a single u32 arg (len 12, val 0 for the START ops);
     *   mt76_npu_send_txrx_addr ships {dir, in_count, out_status,
     *   out_count} (len 24) for SET_ADDR_ELEM/SET_SESSION/RESET_BA.
     * The r29 "len == 12 -> ifidx = payload[0]" alias was exactly wrong:
     * payload[0] is the val argument (0), so every START/STOP op was
     * rewritten to SET_ADDR_ELEM(0, 0) and FAILed (r29/r30 boot stalls).
     * Dispatch on the header ifindex; the START cases ignore dir/addr.
     */
#ifndef WFO_MT7996_HOST_TEST
    /* r30 telemetry: last INODE op served by this handler (0x1e903fd8);
     * if it freezes on 2/7 while flags stay 0x2x, the case body hung. */
    ((volatile uint32_t *)(uintptr_t)(NPU_SHMEM_BASE + 0x3fc0u))[6] = ifidx;
#endif
    switch (ifidx) {
    case WLAN_INODE_SET_ADDR_ELEM:
        if (dir >= MT7996_WFO_ADDR_ELEM_NUM || addr == 0u || addr >= 0xC0000000u)
            return NPU_RPC_FAIL;
        g_mt7996_wfo.addr_elem_pa[dir] = addr;
        mt7996_rro_reset_addr_elem(dir);
        return NPU_RPC_OK;

    case WLAN_INODE_SET_SESSION:
        if (addr == 0u || addr >= 0xC0000000u)
            return NPU_RPC_FAIL;
        g_mt7996_wfo.session_pa = addr;
        mt7996_rro_reset_session_table();
        return NPU_RPC_OK;

    case WLAN_INODE_START_STAGE1:
        /* Stage 1 start: enable RRO & slow-path.  The FE TDMA block
         * (0x1fb5xxxx) is NOT reachable from the NPU RV32 harts: any
         * access wedges the mailbox hart (r29 serial: stall right after
         * "failed setting NPU wlan txrx addr2").  tdma_initialized stays
         * 0 forever, which gates txdone_drain/tdma_rx_poll/tx_enqueue;
         * host delivery rides RRO -> slow_rx -> HostADPT GDMA instead.
         * mt7996_tdma_init_tx/rx must not be called on this platform. */
        wfo_ring_catchup("stage1");
        g_mt7996_wfo.stop_req = 0u;
        g_mt7996_wfo.rro_active = 1u;
        g_mt7996_wfo.slow_path_active = 1u;
        g_mt7996_wfo.txdone_active = 1u;
        wfo_fence();
        return NPU_RPC_OK;

    case WLAN_INODE_RESET_BA_SESSION:
        mt7996_rro_reset_ba_session(dir);
        return NPU_RPC_OK;

    case WLAN_INODE_STOP_REQUEST:
        /* Safe stop request: halt all worker hot loops cleanly */
        g_mt7996_wfo.stop_req = 1u;
        g_mt7996_wfo.rro_active = 0u;
        g_mt7996_wfo.tx_fast_active = 0u;
        g_mt7996_wfo.slow_path_active = 0u;
        g_mt7996_wfo.txdone_active = 0u;
        wfo_fence();
        return NPU_RPC_OK;

    case WLAN_INODE_SET_EMI_KITE:
        /* HW-RRO v3.1 (Kite) EMI ring is explicitly unsupported on MT7996 Eagle */
        return NPU_RPC_FAIL;

    case WLAN_INODE_RESET_POOLS:
        mt7996_pool_reset_all();
        g_mt7996_wfo.tdma_initialized = 0u;
        return NPU_RPC_OK;

    case WLAN_INODE_START_STAGE2:
        /* Stage 2 start: release full TX fast/slow + RRO + HostADPT pipeline */
        wfo_ring_catchup("stage2");
        g_mt7996_wfo.hadpt_reinit_tx = 1u;
        g_mt7996_wfo.hadpt_reinit_rx = 1u;
        g_mt7996_wfo.stop_req = 0u;
        g_mt7996_wfo.rro_active = 1u;
        g_mt7996_wfo.tx_fast_active = 1u;
        g_mt7996_wfo.slow_path_active = 1u;
        g_mt7996_wfo.txdone_active = 1u;
        wfo_fence();
        return NPU_RPC_OK;

    default:
        return NPU_RPC_FAIL;
    }
}

static int wfo_handle_set_wait(struct wfo_wlan_mbox_data *msg, uint16_t len)
{
    uint32_t ifidx = wfo_wlan_ifindex(msg);
    uint32_t v0 = (len >= 12u) ? rd_u32(msg->d) : 0u;

    switch (msg->func_id) {
    case WLAN_SET_PCIE_ADDR:
        return wfo_handle_set_pcie_addr(ifidx, v0);

    case WLAN_SET_DESC:
        return wfo_handle_set_desc(ifidx, v0);

    case WLAN_SET_DRAM_BA_NODE_ADDR:
        if (v0 == 0u || v0 >= 0xC0000000u)
            return NPU_RPC_FAIL;
        g_mt7996_wfo.ba_base_pa = v0;
        wfo_ring_catchup("ba");
        return NPU_RPC_OK;

    case WLAN_SET_PKT_BUF_ADDR:
        if (v0 == 0u || v0 >= 0xC0000000u)
            return NPU_RPC_FAIL;
        g_mt7996_wfo.pkt_base_pa = v0;
        wfo_ring_catchup("pkt");
        return NPU_RPC_OK;

    case WLAN_SET_IS_FORCE_TO_CPU:
        g_mt7996_wfo.is_force_to_cpu = (uint8_t)(v0 & 1u);
        return NPU_RPC_OK;

    case WLAN_SET_PCIE_PORT_TYPE:
        g_mt7996_wfo.pcie_port_type = (uint8_t)(v0 & 0xFFu);
        return NPU_RPC_OK;

    case WLAN_SET_NPU_BAND0_ONCPU:
        /* No-op stub on MT7996 Eagle: always succeeds */
        return NPU_RPC_OK;

    case WLAN_SET_TX_RING_PCIE_ADDR:
        if (ifidx == 0u)
            g_mt7996_wfo.pcie_tx_b0_reg = v0;
        else if (ifidx == 2u)
            g_mt7996_wfo.pcie_tx_b2_reg = v0;
        else if (ifidx == 3u)
            g_mt7996_wfo.pcie_ack_sn_reg = v0;
        else
            return NPU_RPC_FAIL;
        return NPU_RPC_OK;

    case WLAN_SET_TX_BUF_SPACE_HW_BASE:
        if (ifidx == 0u) {
            g_mt7996_wfo.txd_dram_b0_pa = v0;
        } else if (ifidx == 2u) {
            g_mt7996_wfo.txd_dram_b2_pa = v0;
        } else if (ifidx == 5u) {
            mt7996_tx_init_fast_txd_pool(0u, MT7996_WFO_TX_BAND0_DEPTH);
        } else if (ifidx == 7u) {
            mt7996_tx_init_fast_txd_pool(1u, MT7996_WFO_TX_BAND2_DEPTH);
        } else if (ifidx == 10u) {
            g_mt7996_wfo.txd_dram_b0_ext_pa = v0;
        } else if (ifidx == 12u) {
            g_mt7996_wfo.txd_dram_b2_ext_pa = v0;
        } else {
            return NPU_RPC_FAIL;
        }
        return NPU_RPC_OK;

    case WLAN_SET_RX_RING_TXDONE_BASE:
        if (v0 == 0u || v0 >= 0xC0000000u)
            return NPU_RPC_FAIL;
        g_mt7996_wfo.txfree_ring_pa = v0;
        if (g_mt7996_wfo.txfree_size == 0u)
            g_mt7996_wfo.txfree_size = MT7996_WFO_TXFREE_DEF_DEPTH;
        if (g_mt7996_wfo.pkt_base_pa)
            mt7996_txfree_init_ring(g_mt7996_wfo.txfree_size);
        return NPU_RPC_OK;

    case WLAN_SET_TX_PKT_BUF_ADDR:
        if (v0 == 0u || v0 >= 0xC0000000u)
            return NPU_RPC_FAIL;
        g_mt7996_wfo.tx_pkt_base_pa = v0;
        return NPU_RPC_OK;

    case WLAN_SET_INODE_TXRX_REG_ADDR:
        return wfo_handle_inode_ctrl(ifidx, msg->d, len);

    case WLAN_SET_TX_BUF_CHECK_ADDR:
        if (v0 == 0u || v0 >= 0xC0000000u)
            return NPU_RPC_FAIL;
        g_mt7996_wfo.tx_bufid_base_pa = v0;
        mt7996_pool_clear_tx_bufid_table();
        return NPU_RPC_OK;

    case WLAN_SET_TOKEN_ID_SIZE:
        if (v0 < MT7996_WFO_TX_TOKEN_MIN || v0 > MT7996_WFO_TX_BUF_MAX)
            return NPU_RPC_FAIL;
        g_mt7996_wfo.token_size = v0;
        if (g_mt7996_wfo.sram_ready)
            mt7996_pool_reset_all();
        return NPU_RPC_OK;

    default:
        return NPU_RPC_FAIL;
    }
}

int mt7996_wfo_handle_wifi_mbox(void *buf, uint16_t len)
{
    struct wfo_wlan_mbox_data *msg = (struct wfo_wlan_mbox_data *)buf;
    uint32_t ftype;

    if (!msg || len < 8u)
        return NPU_RPC_FAIL;
    g_mt7996_wfo.stats.mbox_cmds++;
    ftype = wfo_wlan_functype(msg);
    if (ftype == WFO_WLAN_OP_GET)
        return wfo_handle_get_wait(msg, len);
    if (ftype == WFO_WLAN_OP_SET)
        return wfo_handle_set_wait(msg, len);
    return NPU_RPC_FAIL;
}

int mt7996_wfo_poll_hart(uint32_t hart_id)
{
    if (!g_mt7996_wfo.sram_ready)
        return 0;

    if (g_mt7996_wfo.stop_req) {
        if (hart_id < 8u)
            g_mt7996_wfo.hart_idle[hart_id] = 1u;
        return 0;
    }

    switch (hart_id) {
    case 0u:
        /* Hart 0: drain Hardware TDMA TX-Done Completion FIFO (0x1fb50fdc..fe4) */
        return mt7996_tdma_txdone_drain(64u);
    case 1u:
        g_mt7996_wfo.hart_idle[1] = g_mt7996_wfo.rro_active ? 0u : 1u;
        return mt7996_rro_poll_refill(64u);
    case 2u:
        g_mt7996_wfo.hart_idle[2] = g_mt7996_wfo.tx_fast_active ? 0u : 1u;
        return mt7996_tx_poll_hart2(32u);
    case 3u: {
        int did = 0;

        g_mt7996_wfo.hart_idle[3] = g_mt7996_wfo.slow_path_active ? 0u : 1u;
        if (!g_mt7996_wfo.slow_path_active)
            return 0;
        if (mt7996_hostadpt_poll_tx(0u, 32u))
            did = 1;
        if (mt7996_hostadpt_poll_tx(1u, 32u))
            did = 1;
        if (mt7996_hostadpt_drain_rx(0u, 32u))
            did = 1;
        if (mt7996_hostadpt_drain_rx(1u, 32u))
            did = 1;
        return did;
    }
    case 4u:
        g_mt7996_wfo.hart_idle[4] = g_mt7996_wfo.txdone_active ? 0u : 1u;
        return mt7996_txfree_poll_hart4(32u);
    case 5u:
        g_mt7996_wfo.hart_idle[5] = g_mt7996_wfo.rro_active ? 0u : 1u;
        return mt7996_rro_poll_ind_part2(32u);
    case 6u:
        g_mt7996_wfo.hart_idle[6] = g_mt7996_wfo.rro_active ? 0u : 1u;
        return mt7996_rro_poll_ind_part1(32u);
    default:
        return 0;
    }
}

void mt7996_wfo_boot_init(void)
{
#ifndef WFO_MT7996_HOST_TEST
    uintptr_t l2c_va = (uintptr_t)AIROHA_NPU_RV32_L2C_SRAM_BASE;
    uintptr_t sram_end = ((uintptr_t)__sram_work_end + 63u) & ~(uintptr_t)63u;
    uintptr_t main_limit = (uintptr_t)AIROHA_NPU_RV32_SRAM_BASE +
                           (uintptr_t)AIROHA_NPU_L2_SRAM_SIZE_7581;
    uintptr_t main_va;
    uint32_t mib_wfo_main;
    uint32_t h;
    volatile uint32_t *wd = (volatile uint32_t *)(uintptr_t)(NPU_SHMEM_BASE + 0x3fc0u);

    memset(&g_mt7996_wfo, 0, sizeof(g_mt7996_wfo));
    for (h = 0u; h < 8u; h++)
        g_mt7996_wfo.hart_idle[h] = 1u;

    /*
     * r23: the WFDMA rings, TXD_FAST and TX_BUFID tables are accessed by the
     * MT7996 as PCIe bus master; main SRAM has no PCIe inbound alias
     * (silicon-proven: first RX completion -> AER Completion Timeout).  The
     * host publishes a PCIe-visible DRAM region in MIB16 (DTS "wfo-main")
     * before releasing hart 0.  MIB16 == 0 keeps the legacy main-SRAM
     * placement so the FW still boots without the host contract.
     */
    mib_wfo_main = wfo_hw_r32((uint32_t)(AIROHA_NPU_MBOX_BASE +
                                         AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_WFO_MAIN)));
    wd[0] = 0x57460000u;
    wd[1] = mib_wfo_main;
    wd[2] = 0u;
    wd[3] = 0u;
    if (mib_wfo_main) {
        g_mt7996_wfo.main_dram_pa = mib_wfo_main;
        main_va = (uintptr_t)wfo_dram_uncached(mib_wfo_main);
        wd[0] = 0x57460001u; /* DRAM branch taken */
        /*
         * r24: first-touch self-test of the NPU's DRAM uncached window over
         * the whole ring region (host view 0x1e903fc8, 0 = PASS).  If the
         * alias does not land on the DTS PA, every WFDMA ring would be
         * programmed against memory the MT7996 never sees: RX dies before
         * the first BSS starts, exactly the r23 NPU symptom.
         */
        {
            volatile uint32_t *mv = (volatile uint32_t *)main_va;
            uint32_t v0, v1;

            mv[0] = 0xA55A5A5Au;
            mv[WFO_MAIN_TOTAL_BYTES / 4u - 1u] = 0x5AA55AA5u;
            v0 = mv[0];
            v1 = mv[WFO_MAIN_TOTAL_BYTES / 4u - 1u];
            wd[2] = (v0 == 0xA55A5A5Au && v1 == 0x5AA55AA5u) ?
                    0u : ((v0 ^ v1) | 0x80000000u);
            mv[0] = 0u;
            mv[WFO_MAIN_TOTAL_BYTES / 4u - 1u] = 0u;
        }
    } else {
        if (sram_end + WFO_MAIN_TOTAL_BYTES > main_limit) {
            npu_printf("[WFO-MT7996] Main SRAM insufficient: end=0x%08x need=0x%x\n",
                       (uint32_t)sram_end, (uint32_t)WFO_MAIN_TOTAL_BYTES);
            return;
        }
        main_va = sram_end;
    }
    mt7996_pool_init_sram(l2c_va, main_va);
    npu_printf("[WFO-MT7996] Eagle BE19000 ready: L2C=0x%08x Main=0x%08x %s PA=0x%08x\n",
               (uint32_t)l2c_va, (uint32_t)main_va,
               g_mt7996_wfo.main_dram_pa ? "DRAM" : "SRAM",
               g_mt7996_wfo.main_dram_pa);
#endif
}

#ifndef WFO_MT7996_HOST_TEST
/* Override weak hooks declared in airoha-npu-firmware/include/npu_internal.h */
int npu_compat_wifi_mbox(void *buf, uint16_t len)
{
    return mt7996_wfo_handle_wifi_mbox(buf, len);
}

void npu_wfo_hw_boot_init(void)
{
    mt7996_wfo_boot_init();
}

int npu_wfo_hw_poll_hart(uint32_t hart_id)
{
    return mt7996_wfo_poll_hart(hart_id);
}

int npu_wfo_hw_owns_hostadpt(void)
{
    return 1;
}

uint32_t npu_wfo_hw_compat_ver(void)
{
    return MT7996_WFO_COMPAT_VERSION;
}

static uint32_t wfo_ring_avail(uint16_t head, uint16_t tail, uint32_t cap)
{
    if (cap == 0u)
        return 0u;
    if (tail >= head)
        return (uint32_t)(tail - head);
    return (cap - (uint32_t)head) + (uint32_t)tail;
}

void npu_wfo_hw_publish_telem(void *wfo_ctrl_dst)
{
    volatile struct npu_wfo_mt7996_telem *t =
        (volatile struct npu_wfo_mt7996_telem *)wfo_ctrl_dst;
    uint32_t tx_cap = g_mt7996_wfo.token_size;
    uint32_t flags = 0u;

    if (!t)
        return;
    if (tx_cap < MT7996_WFO_TX_TOKEN_MIN || tx_cap > MT7996_WFO_TX_BUF_MAX)
        tx_cap = MT7996_WFO_TX_TOKEN_DEFAULT;

    if (g_mt7996_wfo.sram_ready)
        flags |= NPU_WFO_STATE_SRAM_READY;
    if (g_mt7996_wfo.rro_active)
        flags |= NPU_WFO_STATE_RRO_ACTIVE;
    if (g_mt7996_wfo.tx_fast_active)
        flags |= NPU_WFO_STATE_TX_ACTIVE;
    if (g_mt7996_wfo.slow_path_active)
        flags |= NPU_WFO_STATE_SLOW_ACTIVE;
    if (g_mt7996_wfo.txdone_active)
        flags |= NPU_WFO_STATE_TXDONE_ACTIVE;
    if (g_mt7996_wfo.stop_req)
        flags |= NPU_WFO_STATE_STOP_REQ;

    t->compat_ver        = MT7996_WFO_COMPAT_VERSION;
    t->wifi_profile      = 1u;
    t->state_flags       = flags;
    t->rx_buf_free       = wfo_ring_avail(g_mt7996_wfo.rx_pool_head,
                                          g_mt7996_wfo.rx_pool_tail,
                                          MT7996_WFO_RX_BUF_COUNT);
    t->rx_buf_total      = MT7996_WFO_RX_BUF_COUNT;
    t->tx_buf_free       = wfo_ring_avail(g_mt7996_wfo.tx_pool_head,
                                          g_mt7996_wfo.tx_pool_tail,
                                          tx_cap);
    t->tx_buf_total      = tx_cap;
    t->pg_buf_free       = wfo_ring_avail(g_mt7996_wfo.pg_pool_head,
                                          g_mt7996_wfo.pg_pool_tail,
                                          MT7996_WFO_MSDU_PG_COUNT);
    t->pg_buf_total      = MT7996_WFO_MSDU_PG_COUNT;
    t->rro_ind_cmds      = g_mt7996_wfo.stats.rro_ind_cmds;
    t->rro_msdus_fast    = g_mt7996_wfo.stats.rro_msdus_fast;
    t->rro_msdus_slow    = g_mt7996_wfo.stats.rro_msdus_slow;
    t->rro_ack_sn_writes = g_mt7996_wfo.stats.rro_ack_sn_writes;
    t->tdma_tx_enq       = g_mt7996_wfo.stats.tdma_tx_enq;
    t->tdma_tx_fast_free = g_mt7996_wfo.stats.tdma_tx_fast_free;
    t->tdma_tx_ppe_miss  = g_mt7996_wfo.stats.tdma_tx_ppe_miss;
    t->tdma_rx_pkts      = g_mt7996_wfo.stats.tdma_rx_pkts;
    t->tx_fast_pkts      = g_mt7996_wfo.stats.tx_fast_pkts;
    t->tx_slow_pkts      = g_mt7996_wfo.stats.tx_slow_pkts;
    t->txfree_events     = g_mt7996_wfo.stats.txfree_events;
    t->txfree_tokens     = g_mt7996_wfo.stats.txfree_tokens;
    t->hostadpt_tx_pkts  = g_mt7996_wfo.stats.hostadpt_tx_pkts;
    t->hostadpt_rx_pkts  = g_mt7996_wfo.stats.hostadpt_rx_pkts;
    t->pool_rx_fail      = g_mt7996_wfo.stats.pool_rx_alloc_fail;
    t->pool_tx_fail      = g_mt7996_wfo.stats.pool_tx_alloc_fail;
    t->pool_pg_fail      = g_mt7996_wfo.stats.pool_pg_alloc_fail;
    t->mbox_cmds         = g_mt7996_wfo.stats.mbox_cmds;
    wfo_fence();
    t->magic             = NPU_WFO_MT7996_TELEM_MAGIC;
}

/* Pluggable backend registration for OpenNPU airoha_wfo_app.c */
static int mt7996_be_init(uint32_t hart_id, uint32_t wifi_profile)
{
    (void)hart_id;
    return (wifi_profile == 1u) ? 0 : -1;
}

static void mt7996_be_get_stats(struct npu_wfo_backend_stats *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->rx_frames = g_mt7996_wfo.stats.rro_msdus_fast +
                     g_mt7996_wfo.stats.rro_msdus_slow;
    out->tx_frames = g_mt7996_wfo.stats.tx_fast_pkts +
                     g_mt7996_wfo.stats.tx_slow_pkts;
    out->rx_drops = g_mt7996_wfo.stats.pool_rx_alloc_fail;
    out->tx_drops = g_mt7996_wfo.stats.pool_tx_alloc_fail;
}

static const struct npu_wfo_backend_ops g_mt7996_eagle_backend = {
    .name = "mt7996-eagle-rro3",
    .abi_version = NPU_WFO_BACKEND_ABI_VERSION,
    .family = WFO_BACKEND_EAGLE,
    .caps = WFO_CAP_EAGLE_RRO | WFO_CAP_EAGLE_MSDU_PAGE | WFO_CAP_EAGLE_IND_CMD,
    .init = mt7996_be_init,
    .get_stats = mt7996_be_get_stats,
};

NPU_WFO_BACKEND_EXPORT(mt7996_eagle, &g_mt7996_eagle_backend);
#endif
