/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * OpenNPU WiFi offload (WFO) firmware plugin: host-shared descriptor
 * protocol and per-station queue limit / CoDel.  Compiled into the firmware
 * only for WIFI != NOWIFI (see airoha-npu-firmware/Makefile).
 *
 * Supported: the generic host-shared TX/RX software rings in shared SRAM and
 * the per-station site table.  Silicon-specific Eagle RRO/rxdmad/tdma/tx-done
 * and Kite BA/reorder rings are NOT programmed here: their register sequences
 * are not verified in the shared hardware headers, so RING_CFG for those IDs
 * returns WFO_ERR_UNSUPPORTED_RING / NPU_RPC_ENOTSUP and never reports success.
 */
#include "npu_internal.h"
#include "algo_wfo.h"
#include "wfo_protocol.h"
#include "wfo_layout.h"
#include "airoha_wfo_backend.h"

extern const struct npu_wfo_backend_ops *const __npu_wfo_backends_start[];
extern const struct npu_wfo_backend_ops *const __npu_wfo_backends_end[];
static const struct npu_wfo_backend_ops *g_wfo_backend;
static struct wfo_ba_table g_ba_table;

static const struct npu_wfo_backend_ops *wfo_find_backend(uint32_t profile)
{
    const struct npu_wfo_backend_ops *const *p;
    uint32_t want = (profile == 2u) ? WFO_BACKEND_KITE :
                    (profile == 1u) ? WFO_BACKEND_EAGLE : WFO_BACKEND_NONE;
    for (p = __npu_wfo_backends_start; p < __npu_wfo_backends_end; p++) {
        if (*p && (*p)->abi_version == NPU_WFO_BACKEND_ABI_VERSION &&
            (*p)->family == want)
            return *p;
    }
    return NULL;
}


_Static_assert(NPU_SHMEM_OFF_WFO_SITES == WFO_SHMEM_SITES_OFF, "wfo layout");
_Static_assert(NPU_SHMEM_OFF_WFO_TX_RING == WFO_SHMEM_TX_RING_OFF, "wfo layout");
_Static_assert(NPU_SHMEM_OFF_WFO_RX_RING == WFO_SHMEM_RX_RING_OFF, "wfo layout");
_Static_assert(NPU_SHMEM_OFF_WFO_CTRL == WFO_SHMEM_CTRL_OFF, "wfo layout");

#define WFO_SITES ((volatile struct npu_wfo_site *)(uintptr_t) \
    (WFO_SHMEM_BASE + WFO_SHMEM_SITES_OFF))
#define WFO_TX_RING ((volatile struct npu_wfo_tx_desc *)(uintptr_t) \
    (WFO_SHMEM_BASE + WFO_SHMEM_TX_RING_OFF))
#define WFO_RX_RING ((volatile struct npu_wfo_rx_desc *)(uintptr_t) \
    (WFO_SHMEM_BASE + WFO_SHMEM_RX_RING_OFF))
#define WFO_CTRL ((volatile struct npu_wfo_ctrl *)(uintptr_t) \
    (WFO_SHMEM_BASE + WFO_SHMEM_CTRL_OFF))

#define WFO_RING_MASK (WFO_TX_RING_SIZE - 1u)

static void wfo_sync_ba_counters(void)
{
    volatile struct npu_wfo_ctrl *c = WFO_CTRL;

    c->ba_active_sessions = g_ba_table.active;
    c->ba_add_ok = g_ba_table.add_ok;
    c->ba_add_err = g_ba_table.add_err;
    c->ba_del_ok = g_ba_table.del_ok;
    c->ba_flush_count = g_ba_table.flush_count;
    npu_fence_rw_w();
}

static int wfo_ctrl_init(void)
{
    volatile struct npu_wfo_ctrl *c = WFO_CTRL;

    if (c->magic == WFO_CTRL_MAGIC && c->version == WFO_PROTO_VERSION)
        return 0;
    c->magic = 0u;
    npu_fence_rw_w();
    c->version = WFO_PROTO_VERSION;
    c->wifi_profile = npu_sh.wifi_profile;
    c->flags = 0u;
    c->tx_head = 0u;
    c->tx_tail = 0u;
    c->tx_enabled = 0u;
    c->tx_max_outstanding = WFO_TX_RING_SIZE;
    c->rx_head = 0u;
    c->rx_tail = 0u;
    c->rx_enabled = 0u;
    c->rx_reserved = 0u;
    c->tx_accepted = 0u;
    c->tx_drop_limit = 0u;
    c->tx_drop_aqm = 0u;
    c->tx_invalid = 0u;
    c->rx_processed = 0u;
    c->rx_invalid = 0u;
    c->tx_drop_nodrop = 0u;
    c->supported_rings = WFO_CAP_GENERIC_TX | WFO_CAP_GENERIC_RX |
                         WFO_CAP_SITE_QLIMIT | WFO_CAP_SITE_CODEL;
    c->unsupported_rings = WFO_CAP_SILICON_RRO;
    c->ba_active_sessions = 0u;
    c->ba_add_ok = 0u;
    c->ba_add_err = 0u;
    c->ba_del_ok = 0u;
    c->ba_flush_count = 0u;
    npu_wfo_ba_init(&g_ba_table);
    if (!g_wfo_backend)
        g_wfo_backend = wfo_find_backend(npu_sh.wifi_profile);
    if (g_wfo_backend) {
        if (!g_wfo_backend->init ||
            g_wfo_backend->init(0u, npu_sh.wifi_profile) == 0) {
            c->supported_rings |= g_wfo_backend->caps;
            if (g_wfo_backend->caps & (WFO_CAP_EAGLE_RRO | WFO_CAP_KITE_TDMA_RX))
                c->unsupported_rings &= ~WFO_CAP_SILICON_RRO;
        } else {
            g_wfo_backend = NULL;
        }
    }
    npu_fence_rw_w();
    c->magic = WFO_CTRL_MAGIC;
    npu_fence_rw_rw();
    return 0;
}

static void wfo_fill_rsp(struct airoha_npu_mbox_slot *slot, uint32_t cmd,
                         uint32_t status, uint32_t detail, uint32_t value)
{
    struct wfo_cmd_rsp *rsp = (struct wfo_cmd_rsp *)slot->payload;

    memset(rsp, 0, sizeof(*rsp));
    rsp->cmd = cmd;
    rsp->status = status;
    rsp->detail = detail;
    rsp->value = value;
    slot->payload_bytes = sizeof(*rsp);
}

static int wfo_silicon_ring(uint32_t ring_id)
{
    if (ring_id >= WFO_RING_SILICON_EAGLE_RXDMAD &&
        ring_id <= WFO_RING_SILICON_EAGLE_MSDU_PAGE)
        return 1;
    if (ring_id >= WFO_RING_SILICON_KITE_RX &&
        ring_id <= WFO_RING_SILICON_INODE)
        return 1;
    return 0;
}

static int wfo_ring_cfg_common(struct airoha_npu_mbox_slot *slot, uint16_t len,
                               uint32_t wanted_ring)
{
    struct wfo_cmd *cmd = (struct wfo_cmd *)slot->payload;
    volatile struct npu_wfo_ctrl *c = WFO_CTRL;

    if (len < sizeof(*cmd))
        return NPU_RPC_EINVAL;
    if (wfo_silicon_ring(cmd->ring_id)) {
        if (wanted_ring == WFO_RING_GENERIC_TX &&
            g_wfo_backend && g_wfo_backend->ring_cfg &&
            g_wfo_backend->ring_cfg(cmd->ring_id, cmd->action, cmd->arg) == 0) {
            wfo_fill_rsp(slot, cmd->cmd, WFO_ERR_OK, cmd->ring_id,
                         cmd->action);
            return NPU_RPC_OK;
        }
        /* Do not overwrite slot->payload before the sibling app inspects it. */
        return NPU_RPC_ENOTSUP;
    }
    if (cmd->ring_id != wanted_ring) {
        /* Do not overwrite slot->payload before the sibling app inspects it. */
        return NPU_RPC_ENOTSUP;
    }
    if (cmd->action != WFO_RING_ACTION_DISABLE &&
        cmd->action != WFO_RING_ACTION_ENABLE)
        return NPU_RPC_EINVAL;
    if (wanted_ring == WFO_RING_GENERIC_TX)
        c->tx_enabled = cmd->action == WFO_RING_ACTION_ENABLE ? 1u : 0u;
    else
        c->rx_enabled = cmd->action == WFO_RING_ACTION_ENABLE ? 1u : 0u;
    npu_fence_rw_rw();
    wfo_fill_rsp(slot, cmd->cmd, WFO_ERR_OK, cmd->ring_id,
                 (cmd->action == WFO_RING_ACTION_ENABLE) ? 1u : 0u);
    return NPU_RPC_OK;
}

static int wfo_caps_rsp(struct airoha_npu_mbox_slot *slot, uint16_t len,
                        uint32_t caps)
{
    struct wfo_cmd_rsp *rsp = (struct wfo_cmd_rsp *)slot->payload;

    (void)len;
    wfo_fill_rsp(slot, WFO_CMD_GET_CAPS, WFO_ERR_OK, 0u, caps);
    rsp->data[0] = WFO_PROTO_VERSION;
    rsp->data[1] = WFO_MAX_SITES;
    rsp->data[2] = WFO_CTRL->wifi_profile;
    rsp->data[3] = WFO_CTRL->unsupported_rings;
    rsp->data[4] = WFO_TX_RING_SIZE;
    rsp->data[5] = WFO_RX_RING_SIZE;
    return NPU_RPC_OK;
}

static void wfo_store_site_state(volatile struct npu_wfo_site *site,
                                 const struct npu_wfo_site *local)
{
    /* Never write the host-owned config fields or site->done; a concurrent
     * tx_done update from the host must not be overwritten. */
    site->first_above_us = local->first_above_us;
    site->drop_next_us = local->drop_next_us;
    site->count = local->count;
    site->dropping = local->dropping;
    site->above = local->above;
    site->oldest_us = local->oldest_us;
    site->sent = local->sent;
    site->limit_drops = local->limit_drops;
    site->aqm_drops = local->aqm_drops;
    site->last_drop_us = local->last_drop_us;
    npu_fence_rw_w();
}

static void wfo_fill_stats(struct airoha_npu_mbox_slot *slot)
{
    struct wfo_cmd_rsp *rsp = (struct wfo_cmd_rsp *)slot->payload;
    volatile struct npu_wfo_ctrl *c = WFO_CTRL;

    wfo_fill_rsp(slot, WFO_CMD_GET_STATS, WFO_ERR_OK, 0u, 0u);
    rsp->data[0] = c->tx_accepted;
    rsp->data[1] = c->tx_drop_limit;
    rsp->data[2] = c->tx_drop_aqm;
    rsp->data[3] = c->tx_invalid;
    rsp->data[4] = c->rx_processed;
    rsp->data[5] = c->rx_invalid;
    rsp->data[6] = c->tx_drop_nodrop;
    rsp->data[7] = c->tx_enabled | (c->rx_enabled << 1);
}

/* ------------------------------ RX / WED app ------------------------------ */

static int wfo_rx_init(uint32_t hart_id)
{
    (void)hart_id;
    wfo_ctrl_init();
    return NPU_RPC_OK;
}

static int wfo_ba_mbox(struct airoha_npu_mbox_slot *slot, uint16_t len)
{
    struct wfo_cmd *cmd = (struct wfo_cmd *)slot->payload;
    uint32_t rc;

    switch (slot->cmd_opcode) {
    case WFO_CMD_BA_ADD: {
        struct wfo_ba_session_op op;

        if (len < sizeof(*cmd))
            return NPU_RPC_EINVAL;
        op.wcid = cmd->site_id;
        op.tid = cmd->arg[0];
        op.ssn = cmd->arg[1];
        op.win_size = cmd->arg[2];
        op.mode = cmd->arg[3] & 0xFFu;
        op.flags = (cmd->arg[3] >> 8) & 0xFFFFu;
        /* Keep unverified PCIe/WED MMIO out of silicon writes: this tracks
         * clean-room BA (Kite) / RRO (Eagle) session state in software until
         * hardware-validated backend register sequences are registered. */
        rc = npu_wfo_ba_add(&g_ba_table, &op);
        wfo_sync_ba_counters();
        wfo_fill_rsp(slot, WFO_CMD_BA_ADD, rc, op.wcid, op.tid);
        return (rc == WFO_ERR_OK) ? NPU_RPC_OK : NPU_RPC_EINVAL;
    }
    case WFO_CMD_BA_DEL:
        if (len < sizeof(*cmd))
            return NPU_RPC_EINVAL;
        rc = npu_wfo_ba_del(&g_ba_table, cmd->site_id, cmd->arg[0]);
        wfo_sync_ba_counters();
        wfo_fill_rsp(slot, WFO_CMD_BA_DEL, rc, cmd->site_id, cmd->arg[0]);
        return (rc == WFO_ERR_OK) ? NPU_RPC_OK : NPU_RPC_EINVAL;
    case WFO_CMD_BA_FLUSH: {
        uint32_t wcid;
        uint32_t flushed;

        if (len < sizeof(*cmd))
            return NPU_RPC_EINVAL;
        wcid = cmd->site_id;
        flushed = npu_wfo_ba_flush(&g_ba_table, wcid);
        wfo_sync_ba_counters();
        wfo_fill_rsp(slot, WFO_CMD_BA_FLUSH, WFO_ERR_OK, wcid, flushed);
        return NPU_RPC_OK;
    }
    case WFO_CMD_BA_STATS: {
        struct wfo_cmd_rsp *rsp = (struct wfo_cmd_rsp *)slot->payload;

        wfo_fill_rsp(slot, WFO_CMD_BA_STATS, WFO_ERR_OK,
                     WFO_BA_MAX_SESSIONS, g_ba_table.active);
        rsp->data[0] = g_ba_table.active;
        rsp->data[1] = g_ba_table.add_ok;
        rsp->data[2] = g_ba_table.add_err;
        rsp->data[3] = g_ba_table.del_ok;
        rsp->data[4] = g_ba_table.flush_count;
        rsp->data[5] = g_ba_table.dup_rejects;
        rsp->data[6] = g_ba_table.full_rejects;
        rsp->data[7] = WFO_CTRL->wifi_profile;
        return NPU_RPC_OK;
    }
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static int wfo_rx_on_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;

    (void)hart_id;
    if (!slot || len > sizeof(slot->payload))
        return NPU_RPC_EINVAL;
    switch (slot->cmd_opcode) {
    case WFO_CMD_GET_CAPS:
        return wfo_caps_rsp(slot, len, WFO_CAP_GENERIC_RX | WFO_CAP_SITE_QLIMIT |
                              WFO_CAP_SITE_CODEL |
                              (g_wfo_backend ? g_wfo_backend->caps : 0u));
    case WFO_CMD_RING_CFG:
        return wfo_ring_cfg_common(slot, len, WFO_RING_GENERIC_RX);
    case WFO_CMD_GET_STATS:
        wfo_fill_stats(slot);
        return NPU_RPC_OK;
    case WFO_CMD_BA_ADD:
    case WFO_CMD_BA_DEL:
    case WFO_CMD_BA_FLUSH:
    case WFO_CMD_BA_STATS:
        return wfo_ba_mbox(slot, len);
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static void wfo_rx_poll(uint32_t hart_id)
{
    volatile struct npu_wfo_ctrl *c = WFO_CTRL;
    uint32_t head;
    uint32_t tail;

    if (c->magic != WFO_CTRL_MAGIC || !c->rx_enabled)
        return;
    head = c->rx_head;
    tail = c->rx_tail;
    while (head != tail) {
        volatile struct npu_wfo_rx_desc *d = &WFO_RX_RING[head & WFO_RING_MASK];
        uint32_t seq = d->seq;

        if (!(d->flags & WFO_TX_F_VALID)) {
            d->status = WFO_DESC_INVALID;
            d->done_seq = seq;
            c->rx_invalid++;
            head++;
            continue;
        }
        if (d->len == 0u || d->len > 4096u || d->data_ptr == 0u) {
            d->status = WFO_DESC_INVALID;
            d->done_seq = seq;
            c->rx_invalid++;
        } else {
            struct npu_pkt_desc pkt;
            uint32_t dst = (d->flags & WFO_RX_F_DST_FPORT_MASK) >>
                           WFO_RX_F_DST_FPORT_SHIFT;

            memset(&pkt, 0, sizeof(pkt));
            pkt.data = (uint8_t *)(uintptr_t)d->data_ptr;
            pkt.len = (uint16_t)d->len;
            pkt.src_fport = AIROHA_FP_WDMA;
            pkt.dst_fport = dst ? (uint8_t)dst : (uint8_t)AIROHA_FP_GDMA1;
            pkt.channel = (uint8_t)d->sta_id;
            pkt.qid = 0u;
            if (npu_pkt_emit_cookie(hart_id, &pkt, 0u) == 0) {
                d->status = WFO_DESC_EMITTED;
                c->rx_processed++;
            } else {
                d->status = WFO_DESC_EMIT_FULL;
            }
            d->done_seq = seq;
        }
        npu_fence_rw_w();
        head++;
        c->rx_head = head;
    }
    c->rx_head = head;
}

/* ------------------------------ TX / CoDel app ----------------------------- */

static int wfo_tx_init(uint32_t hart_id)
{
    (void)hart_id;
    wfo_ctrl_init();
    return NPU_RPC_OK;
}

static int wfo_site_set(struct airoha_npu_mbox_slot *slot, uint16_t len)
{
    struct wfo_site_op *op = (struct wfo_site_op *)slot->payload;
    volatile struct npu_wfo_site *site;
    struct npu_wfo_site tmp;

    if (len < sizeof(*op))
        return NPU_RPC_EINVAL;
    if (op->site_id >= WFO_MAX_SITES) {
        wfo_fill_rsp(slot, WFO_CMD_SITE_SET, WFO_ERR_BAD_SITE, op->site_id, 0u);
        return NPU_RPC_EINVAL;
    }
    site = &WFO_SITES[op->site_id];
    site->valid = 0u;
    npu_fence_rw_w();
    memset(&tmp, 0, sizeof(tmp));
    tmp.valid = op->cfg.valid;
    tmp.flags = op->cfg.flags;
    tmp.limit_frames = op->cfg.limit_frames;
    tmp.target_frames = op->cfg.target_frames;
    tmp.interval_us = op->cfg.interval_us;
    tmp.delay_us = op->cfg.delay_us;
    tmp.min_q = op->cfg.min_q;
    tmp.small_len = op->cfg.small_len;
    *site = tmp;
    npu_fence_rw_rw();
    wfo_fill_rsp(slot, WFO_CMD_SITE_SET, WFO_ERR_OK, op->site_id, tmp.flags);
    return NPU_RPC_OK;
}

static int wfo_site_get(struct airoha_npu_mbox_slot *slot, uint16_t len)
{
    struct wfo_site_op *op = (struct wfo_site_op *)slot->payload;
    struct wfo_site_rsp *rsp;

    if (len < sizeof(*op))
        return NPU_RPC_EINVAL;
    if (op->site_id >= WFO_MAX_SITES) {
        wfo_fill_rsp(slot, WFO_CMD_SITE_GET, WFO_ERR_BAD_SITE, op->site_id, 0u);
        return NPU_RPC_EINVAL;
    }
    memset(slot->payload, 0, sizeof(*rsp));
    rsp = (struct wfo_site_rsp *)slot->payload;
    rsp->rsp.cmd = WFO_CMD_SITE_GET;
    rsp->rsp.status = WFO_ERR_OK;
    rsp->rsp.detail = op->site_id;
    rsp->rsp.value = 1u;
    rsp->site = WFO_SITES[op->site_id];
    slot->payload_bytes = sizeof(*rsp);
    return NPU_RPC_OK;
}

static int wfo_site_reset(struct airoha_npu_mbox_slot *slot, uint16_t len)
{
    struct wfo_site_op *op = (struct wfo_site_op *)slot->payload;
    struct npu_wfo_site tmp;

    if (len < sizeof(*op))
        return NPU_RPC_EINVAL;
    if (op->site_id >= WFO_MAX_SITES) {
        wfo_fill_rsp(slot, WFO_CMD_SITE_RESET, WFO_ERR_BAD_SITE,
                     op->site_id, 0u);
        return NPU_RPC_EINVAL;
    }
    tmp = WFO_SITES[op->site_id];
    npu_wfo_site_reset_state(&tmp);
    WFO_SITES[op->site_id] = tmp;
    npu_fence_rw_rw();
    wfo_fill_rsp(slot, WFO_CMD_SITE_RESET, WFO_ERR_OK, op->site_id, 0u);
    return NPU_RPC_OK;
}

static int wfo_tx_on_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;

    (void)hart_id;
    if (!slot || len > sizeof(slot->payload))
        return NPU_RPC_EINVAL;
    switch (slot->cmd_opcode) {
    case WFO_CMD_GET_CAPS:
        return wfo_caps_rsp(slot, len, WFO_CAP_GENERIC_TX |
                              WFO_CAP_SITE_QLIMIT | WFO_CAP_SITE_CODEL |
                              (g_wfo_backend ? g_wfo_backend->caps : 0u));
    case WFO_CMD_RING_CFG:
        return wfo_ring_cfg_common(slot, len, WFO_RING_GENERIC_TX);
    case WFO_CMD_SITE_SET:
        return wfo_site_set(slot, len);
    case WFO_CMD_SITE_GET:
        return wfo_site_get(slot, len);
    case WFO_CMD_SITE_RESET:
        return wfo_site_reset(slot, len);
    case WFO_CMD_GET_STATS:
        wfo_fill_stats(slot);
        return NPU_RPC_OK;
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static void wfo_tx_poll(uint32_t hart_id)
{
    volatile struct npu_wfo_ctrl *c = WFO_CTRL;
    uint32_t head;
    uint32_t tail;

    if (c->magic != WFO_CTRL_MAGIC || !c->tx_enabled)
        return;
    head = c->tx_head;
    tail = c->tx_tail;
    while (head != tail) {
        volatile struct npu_wfo_tx_desc *d = &WFO_TX_RING[head & WFO_RING_MASK];
        uint32_t seq = d->seq;
        uint32_t len = d->len;
        uint32_t sta = d->sta_id;
        uint32_t flags = d->flags;
        uint32_t now = npu_now_us();
        int bypass = (flags & (WFO_TX_F_MGMT | WFO_TX_F_NO_DROP)) != 0u;

        if (!(flags & WFO_TX_F_VALID) || len == 0u || len > 4096u ||
            d->data_ptr == 0u) {
            d->status = WFO_DESC_INVALID;
            d->done_seq = seq;
            c->tx_invalid++;
            npu_fence_rw_w();
            head++;
            continue;
        }
        if (!bypass && sta < WFO_MAX_SITES) {
            volatile struct npu_wfo_site *site = &WFO_SITES[sta];
            struct npu_wfo_site local = *site;
            int dec = npu_wfo_site_decide(&local, len, now);
            uint32_t q = local.sent >= local.done ? local.sent - local.done : 0u;

            if (dec == WFO_DECIDE_DROP_LIMIT) {
                wfo_store_site_state(site, &local);
                d->status = WFO_DESC_DROP_LIMIT;
                d->done_seq = seq;
                c->tx_drop_limit++;
                head++;
                continue;
            }
            if (dec == WFO_DECIDE_DROP_AQM) {
                wfo_store_site_state(site, &local);
                d->status = WFO_DESC_DROP_AQM;
                d->done_seq = seq;
                c->tx_drop_aqm++;
                head++;
                continue;
            }
            /* Pass: emit first, then account sent/oldest. */
            {
                struct npu_pkt_desc pkt;
                uint32_t src = (flags & WFO_TX_F_SRC_FPORT_MASK) >>
                               WFO_TX_F_SRC_FPORT_SHIFT;
                uint32_t qid = (flags & WFO_TX_F_QID_MASK) >> WFO_TX_F_QID_SHIFT;

                memset(&pkt, 0, sizeof(pkt));
                pkt.data = (uint8_t *)(uintptr_t)d->data_ptr;
                pkt.len = (uint16_t)len;
                pkt.src_fport = src ? (uint8_t)src : (uint8_t)AIROHA_FP_GDMA1;
                pkt.dst_fport = AIROHA_FP_WDMA;
                pkt.qid = (uint8_t)qid;
                pkt.stag_or_gem = (uint16_t)sta;
                if (npu_pkt_emit_cookie(hart_id, &pkt, 0u) == 0) {
                    if (q == 0u)
                        local.oldest_us = now;
                    local.sent++;
                    wfo_store_site_state(site, &local);
                    d->status = WFO_DESC_ACCEPTED;
                    c->tx_accepted++;
                } else {
                    wfo_store_site_state(site, &local);
                    d->status = WFO_DESC_EMIT_FULL;
                }
                d->done_seq = seq;
            }
        } else {
            /* No site entry (or bypass): pass without station accounting. */
            struct npu_pkt_desc pkt;
            uint32_t src = (flags & WFO_TX_F_SRC_FPORT_MASK) >>
                           WFO_TX_F_SRC_FPORT_SHIFT;
            uint32_t qid = (flags & WFO_TX_F_QID_MASK) >> WFO_TX_F_QID_SHIFT;

            memset(&pkt, 0, sizeof(pkt));
            pkt.data = (uint8_t *)(uintptr_t)d->data_ptr;
            pkt.len = (uint16_t)len;
            pkt.src_fport = src ? (uint8_t)src : (uint8_t)AIROHA_FP_GDMA1;
            pkt.dst_fport = AIROHA_FP_WDMA;
            pkt.qid = (uint8_t)qid;
            pkt.stag_or_gem = (uint16_t)sta;
            if (npu_pkt_emit_cookie(hart_id, &pkt, 0u) == 0) {
                d->status = WFO_DESC_ACCEPTED;
                c->tx_accepted++;
            } else {
                d->status = WFO_DESC_EMIT_FULL;
            }
            d->done_seq = seq;
        }
        npu_fence_rw_w();
        head++;
        c->tx_head = head;
    }
    c->tx_head = head;
}

static const struct npu_hart_app wfo_rx_app = {
    .name = "wfo-rx",
    .preferred_hart = 1,
    .mbox_func_id = AIROHA_MFUNC_WIFI,
    .init = wfo_rx_init,
    .on_mbox = wfo_rx_on_mbox,
    .on_packet = 0,
    .poll_tick = wfo_rx_poll,
};
NPU_APP_EXPORT(wfo_rx, &wfo_rx_app);

static const struct npu_hart_app wfo_tx_app = {
    .name = "wfo-tx",
    .preferred_hart = 2,
    .mbox_func_id = AIROHA_MFUNC_WIFI,
    .init = wfo_tx_init,
    .on_mbox = wfo_tx_on_mbox,
    .on_packet = 0,
    .poll_tick = wfo_tx_poll,
};
NPU_APP_EXPORT(wfo_tx, &wfo_tx_app);
