/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * MFUNC_M2U: IPTV multicast-to-unicast descriptor duplication/rewrite
 * (hart 5, or the fallback hart on smaller SoCs).  All per-subscriber
 * decisions run on the NPU; the host only provisions the shared subscriber
 * table (npu_shared.m2u_subs).  Frame copies live in the NOLOAD shared pool
 * at 0x1e904000 so the emitted pkt_out descriptors reference host-visible
 * memory without any host copy step.
 */
#include "npu_internal.h"
#include "algo_m2u.h"

#define M2U_CMD_GET_STATS 0u
#define M2U_CMD_SET_ENABLE 1u
#define M2U_CMD_RESET_STATS 2u

extern uint8_t __shared_pool_start[];

static uint32_t g_m2u_used;

static int m2u_reclaim(uint32_t hart_id)
{
    uint32_t i;
    int reclaimed = 0;

    if (hart_id >= NPU_HARTS_MAX)
        return 0;
    for (i = 0; i < NPU_PKT_OUT_DEPTH; i++) {
        volatile struct npu_pkt_out *slot = &npu_sh.pkt_out[hart_id][i];

        if (slot->flags & NPU_PKTOUT_F_VALID)
            continue;
        if ((slot->cookie & 0xFFFF0000u) == NPU_PKTOUT_COOKIE_M2U) {
            uint32_t b = slot->cookie & 0xFFFFu;

            if (b < NPU_M2U_POOL_BUFFERS)
                g_m2u_used &= ~(1u << b);
            slot->cookie = 0u;
            reclaimed = 1;
        }
    }
    return reclaimed;
}

static int m2u_init(uint32_t hart_id)
{
    (void)hart_id;
    g_m2u_used = 0u;
    if (npu_sh.m2u_ctrl.magic != NPU_M2U_CTRL_MAGIC) {
        npu_sh.m2u_ctrl.magic = NPU_M2U_CTRL_MAGIC;
        npu_sh.m2u_ctrl.enabled = 1u;
    }
    return NPU_RPC_OK;
}

static int m2u_on_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;

    (void)hart_id;
    if (!slot || len > sizeof(slot->payload))
        return NPU_RPC_EINVAL;
    switch (slot->cmd_opcode) {
    case M2U_CMD_GET_STATS: {
        struct npu_m2u_ctrl *out = (struct npu_m2u_ctrl *)slot->payload;

        *out = npu_sh.m2u_ctrl;
        slot->payload_bytes = sizeof(*out);
        return NPU_RPC_OK;
    }
    case M2U_CMD_SET_ENABLE: {
        uint32_t *p = (uint32_t *)slot->payload;

        if (len < 4u)
            return NPU_RPC_EINVAL;
        npu_sh.m2u_ctrl.enabled = p[0] ? 1u : 0u;
        if (npu_sh.m2u_ctrl.magic != NPU_M2U_CTRL_MAGIC)
            npu_sh.m2u_ctrl.magic = NPU_M2U_CTRL_MAGIC;
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case M2U_CMD_RESET_STATS:
        npu_sh.m2u_ctrl.duplicates = 0u;
        npu_sh.m2u_ctrl.drop_nobuf = 0u;
        npu_sh.m2u_ctrl.drop_ring = 0u;
        npu_sh.m2u_ctrl.unmatched = 0u;
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static int m2u_on_packet(uint32_t hart_id, struct npu_pkt_desc *pkt)
{
    uint32_t i;
    uint32_t emitted = 0;
    int any_match = 0;

    if (!pkt || !pkt->data)
        return NPU_RPC_EINVAL;
    if (npu_sh.m2u_ctrl.magic != NPU_M2U_CTRL_MAGIC || !npu_sh.m2u_ctrl.enabled)
        return NPU_RPC_ENOTSUP;
    m2u_reclaim(hart_id);

    for (i = 0; i < NPU_M2U_SUBS; i++) {
        const struct npu_m2u_sub *sub = &npu_sh.m2u_subs[i];
        struct npu_pkt_desc dup;
        uint32_t b;
        uint8_t *copy;
        int found = 0;

        if (!npu_m2u_sub_matches(sub, pkt->stag_or_gem))
            continue;
        any_match = 1;
        if (pkt->len > NPU_M2U_BUFFER_SIZE) {
            npu_sh.m2u_ctrl.drop_nobuf++;
            return NPU_RPC_EINVAL;
        }
        for (b = 0; b < NPU_M2U_POOL_BUFFERS; b++) {
            if ((g_m2u_used & (1u << b)) == 0u) {
                found = 1;
                break;
            }
        }
        if (!found) {
            npu_sh.m2u_ctrl.drop_nobuf++;
            continue;
        }
        copy = __shared_pool_start + (b * NPU_M2U_BUFFER_SIZE);
        memcpy(copy, pkt->data, pkt->len);
        if (npu_m2u_rewrite_frame(copy, pkt->len, sub) != NPU_M2U_OK) {
            npu_sh.m2u_ctrl.drop_nobuf++;
            continue;
        }
        dup = *pkt;
        dup.data = copy;
        dup.dst_fport = sub->dst_fport;
        if (npu_pkt_emit_cookie(hart_id, &dup,
                                NPU_PKTOUT_COOKIE_M2U | b) != 0) {
            npu_sh.m2u_ctrl.drop_ring++;
            continue;
        }
        g_m2u_used |= (1u << b);
        npu_sh.m2u_subs[i].hits++;
        npu_sh.m2u_ctrl.duplicates++;
        emitted++;
    }
    if (!any_match) {
        npu_sh.m2u_ctrl.unmatched++;
        return NPU_RPC_ENOTSUP;
    }
    if (emitted)
        npu_sh.m2u_ctrl.seq++;
    return NPU_RPC_OK;
}

static void m2u_poll(uint32_t hart_id)
{
    if (m2u_reclaim(hart_id))
        npu_hart_mark_busy(hart_id);
}

static const struct npu_hart_app m2u_app = {
    .name = "m2u",
    .preferred_hart = 6,
    .mbox_func_id = AIROHA_MFUNC_M2U,
    .init = m2u_init,
    .on_mbox = m2u_on_mbox,
    .on_packet = m2u_on_packet,
    .poll_tick = m2u_poll,
};
NPU_APP_EXPORT(m2u, &m2u_app);
