/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * MFUNC_TR471 (func_id=4): Wire-speed 10G BBF TR-471 (OB-UDPST) UDP
 * generator & one-way delay variation (OWDV) receiver micro-app.
 * Uses RV32 mcycle nanosecond pacing and zero-copy NPU Bridge egress.
 */
#include "npu_internal.h"
#include "npu_bridge.h"
#include "algo_tr471.h"

static struct npu_tr471_state g_tr471 __attribute__((aligned(64)));
static uint8_t g_tr471_pkt_buf[1536] __attribute__((aligned(64)));
static uint32_t g_tr471_owner;
static uint8_t g_tr471_owner_set;

struct tr471_rx_sample_req {
    uint32_t seq;
    uint32_t payload_len;
    uint32_t tx_ts_us;
    uint32_t rx_ts_us;
};

static int tr471_init(uint32_t hart_id)
{
    g_tr471_owner = hart_id;
    g_tr471_owner_set = 1u;
    npu_tr471_init(&g_tr471, npu_cpu_mhz());
    return NPU_RPC_OK;
}

static int tr471_on_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;
    uint64_t now_cyc = npu_rdmcycle64();

    if (!slot || len > sizeof(slot->payload) || hart_id >= NPU_HARTS_MAX)
        return NPU_RPC_EINVAL;

    switch (slot->cmd_opcode) {
    case AIROHA_NPU_TR471_CMD_START: {
        struct airoha_npu_tr471_cfg cfg;

        if (len < sizeof(cfg))
            return NPU_RPC_EINVAL;
        memcpy(&cfg, slot->payload, sizeof(cfg));
        g_tr471.cpu_mhz = npu_cpu_mhz();
        if (npu_tr471_start(&g_tr471, &cfg, now_cyc) != 0)
            return NPU_RPC_EINVAL;
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_TR471_CMD_STOP:
        npu_tr471_stop(&g_tr471);
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    case AIROHA_NPU_TR471_CMD_GET_STATS: {
        struct airoha_npu_tr471_stats *out =
            (struct airoha_npu_tr471_stats *)slot->payload;

        npu_tr471_get_stats(&g_tr471, now_cyc, hart_id, out);
        slot->payload_bytes = sizeof(*out);
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_TR471_CMD_RX_SAMPLE: {
        struct tr471_rx_sample_req req;

        if (len < sizeof(req))
            return NPU_RPC_EINVAL;
        memcpy(&req, slot->payload, sizeof(req));
        npu_tr471_rx_ingest(&g_tr471, req.seq, req.payload_len,
                            req.tx_ts_us, req.rx_ts_us);
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static int tr471_on_packet(uint32_t hart_id, struct npu_pkt_desc *pkt)
{
    const uint8_t *f;
    uint32_t seq, tx_ts;

    (void)hart_id;
    if (!pkt || !pkt->data || !g_tr471.active || !(g_tr471.cfg.flags & 2u))
        return NPU_RPC_ENOTSUP;
    if (pkt->len < NPU_TR471_ETH_OVERHEAD + 8u)
        return NPU_RPC_EINVAL;

    f = pkt->data + NPU_TR471_ETH_OVERHEAD;
    seq = ((uint32_t)f[0] << 24) | ((uint32_t)f[1] << 16) |
          ((uint32_t)f[2] << 8) | f[3];
    tx_ts = ((uint32_t)f[4] << 24) | ((uint32_t)f[5] << 16) |
            ((uint32_t)f[6] << 8) | f[7];
    npu_tr471_rx_ingest(&g_tr471, seq, pkt->len - NPU_TR471_ETH_OVERHEAD,
                        tx_ts, npu_now_us());
    return NPU_RPC_OK;
}

static void tr471_poll(uint32_t hart_id)
{
    uint32_t due, i;

    if (!g_tr471_owner_set || g_tr471_owner != hart_id || !g_tr471.active)
        return;

    due = npu_tr471_tx_due(&g_tr471, npu_rdmcycle64(), 16u);
    if (!due)
        return;

    npu_hart_mark_busy(hart_id);
    for (i = 0u; i < due; i++) {
        uint32_t seq = g_tr471.tx_seq - (due - 1u - i);
        uint32_t ts = npu_now_us();
        struct npu_bridge_desc bd;

        memset(&bd, 0, sizeof(bd));
        bd.ch = (g_tr471.cfg.bridge_ch < NPU_BRIDGE_MAX_CH) ?
                g_tr471.cfg.bridge_ch : 0u;
        bd.pkt_paddr = (uint32_t)(uintptr_t)g_tr471_pkt_buf;
        bd.pkt_len = (uint16_t)(g_tr471.cfg.payload_bytes + NPU_TR471_ETH_OVERHEAD);
        bd.meta0 = ((uint32_t)g_tr471.cfg.dst_fport & 0xFu) << 16;
        /* Patch 32-bit sequence + 32-bit TX microsecond timestamp inline via Bridge! */
        bd.patches[0] = npu_bridge_encode_patch(NPU_TR471_ETH_OVERHEAD,
                                                (uint16_t)(seq >> 16));
        bd.patches[1] = npu_bridge_encode_patch(NPU_TR471_ETH_OVERHEAD + 2u,
                                                (uint16_t)(seq & 0xFFFFu));
        bd.patches[2] = npu_bridge_encode_patch(NPU_TR471_ETH_OVERHEAD + 4u,
                                                (uint16_t)(ts >> 16));
        bd.patches[3] = npu_bridge_encode_patch(NPU_TR471_ETH_OVERHEAD + 6u,
                                                (uint16_t)(ts & 0xFFFFu));
        bd.num_patches = 4u;
        npu_bridge_tx_submit(&bd);
    }
}

static const struct npu_hart_app tr471_app = {
    .name = "tr471",
    .preferred_hart = 4,
    .mbox_func_id = AIROHA_MFUNC_TR471,
    .init = tr471_init,
    .on_mbox = tr471_on_mbox,
    .on_packet = tr471_on_packet,
    .poll_tick = tr471_poll,
};
NPU_APP_EXPORT(tr471, &tr471_app);
