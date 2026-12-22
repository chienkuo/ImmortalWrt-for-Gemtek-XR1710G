/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * MFUNC_TUNNEL: dual-hart VXLAN, 4-segment SRv6 and MAP-T transforms on packet
 * descriptors (per-hart state avoids cross-hart races when Encap runs on
 * NPU_ROLE_TUNNEL and Decap runs on NPU_ROLE_TUNNEL_DECAP).
 *
 * pkt->tunnel_id low nibble selects the operation:
 *   0 VXLAN encap, 1 VXLAN decap, 2 SRv6 encap, 3 SRv6 decap,
 *   4 MAP-T encap, 5 MAP-T decap.
 * Encapsulation requires 128 bytes of accessible headroom before pkt->data
 * (largest case: 4-segment SRv6, 14+40+8+64 = 126 bytes).
 */
#include "npu_internal.h"
#include "algo_tunnel.h"

struct npu_tunnel_inst {
    struct npu_tunnel_vxlan_cfg vxlan;
    struct npu_tunnel_srv6_cfg srv6;
    struct npu_tunnel_mapt_cfg mapt;
    uint32_t mtu;
    struct airoha_npu_tunnel_stats stats;
} __attribute__((aligned(64)));

static struct npu_tunnel_inst g_tun[NPU_HARTS_MAX] __attribute__((aligned(64)));

static inline uint32_t tunnel_dir(uint32_t hart_id)
{
    return (hart_id < NPU_HARTS_MAX &&
            npu_sh.role_id[hart_id] == NPU_ROLE_TUNNEL_DECAP) ? 1u : 0u;
}

static int tunnel_init(uint32_t hart_id)
{
    struct npu_tunnel_inst *t;

    if (hart_id >= NPU_HARTS_MAX)
        return NPU_RPC_EINVAL;
    t = &g_tun[hart_id];
    memset(t, 0, sizeof(*t));
    t->vxlan.src_port = 49152u;
    t->vxlan.dst_port = 4789u;
    t->vxlan.ttl = 64u;
    t->vxlan.vni = 0u;
    t->srv6.nsegs = 1u;
    t->srv6.hop_limit = 64u;
    t->mapt.ttl = 64u;
    t->mapt.hop_limit = 64u;
    t->mtu = NPU_TUN_MTU_DEFAULT;
    t->stats.direction = tunnel_dir(hart_id);
    t->stats.hart_id = hart_id;
    return NPU_RPC_OK;
}

static int tunnel_on_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;
    struct npu_tunnel_inst *t;

    if (!slot || len > sizeof(slot->payload) || hart_id >= NPU_HARTS_MAX)
        return NPU_RPC_EINVAL;
    t = &g_tun[hart_id];
    switch (slot->cmd_opcode) {
    case AIROHA_NPU_TUN_CMD_SET_VXLAN:
        if (len < sizeof(t->vxlan))
            return NPU_RPC_EINVAL;
        memcpy(&t->vxlan, slot->payload, sizeof(t->vxlan));
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    case AIROHA_NPU_TUN_CMD_SET_SRV6:
        if (len < sizeof(t->srv6))
            return NPU_RPC_EINVAL;
        memcpy(&t->srv6, slot->payload, sizeof(t->srv6));
        if (t->srv6.nsegs == 0u || t->srv6.nsegs > NPU_SRV6_MAX_SEGS)
            return NPU_RPC_EINVAL;
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    case AIROHA_NPU_TUN_CMD_SET_MAPT:
        if (len < sizeof(t->mapt))
            return NPU_RPC_EINVAL;
        memcpy(&t->mapt, slot->payload, sizeof(t->mapt));
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    case AIROHA_NPU_TUN_CMD_SET_MTU: {
        uint32_t *p = (uint32_t *)slot->payload;

        if (len < 4u)
            return NPU_RPC_EINVAL;
        if (p[0] < 576u || p[0] > 9216u)
            return NPU_RPC_EINVAL;
        t->mtu = p[0];
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_TUN_CMD_GET_STATS: {
        struct airoha_npu_tunnel_stats *out =
            (struct airoha_npu_tunnel_stats *)slot->payload;

        t->stats.direction = tunnel_dir(hart_id);
        t->stats.hart_id = hart_id;
        *out = t->stats;
        slot->payload_bytes = sizeof(*out);
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_TUN_CMD_SELF_TEST: {
        uint8_t buf[256];
        uint32_t inner_len = 64u;
        uint32_t stripped = 0u;
        uint32_t dir = tunnel_dir(hart_id);
        int rc;

        memset(buf, 0, sizeof(buf));
        buf[128u + 12u] = 0x08u;
        buf[128u + 13u] = 0x00u;
        buf[128u + 14u] = 0x45u;
        buf[128u + 17u] = (uint8_t)(inner_len - 14u);
        buf[128u + 22u] = 64u;
        buf[128u + 23u] = 17u;
        rc = npu_vxlan_encap(buf + 128u, 128u, inner_len, t->mtu, &t->vxlan);
        if (rc < 0) {
            if (rc == NPU_TUN_ERR_MTU)
                t->stats.mtu_errors++;
            else
                t->stats.room_errors++;
            return NPU_RPC_EIO;
        }
        if (dir == 0u) {
            t->stats.encap_ok++;
        } else {
            int dec = npu_vxlan_decap(buf + 128u - NPU_VXLAN_HDR_LEN,
                                      (uint32_t)rc, &t->vxlan, &stripped);
            if (dec != (int)inner_len || stripped != NPU_VXLAN_HDR_LEN) {
                t->stats.fmt_errors++;
                return NPU_RPC_EIO;
            }
            t->stats.decap_ok++;
        }
        t->stats.direction = dir;
        t->stats.hart_id = hart_id;
        *(struct airoha_npu_tunnel_stats *)slot->payload = t->stats;
        slot->payload_bytes = sizeof(t->stats);
        return NPU_RPC_OK;
    }
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static int tunnel_on_packet(uint32_t hart_id, struct npu_pkt_desc *pkt)
{
    struct npu_tunnel_inst *t;
    uint32_t op;
    uint32_t stripped = 0;
    int rc;

    if (!pkt || !pkt->data || hart_id >= NPU_HARTS_MAX)
        return NPU_RPC_EINVAL;
    t = &g_tun[hart_id];
    op = pkt->tunnel_id & 0x0fu;
#if !defined(SOC_AN7552)
    {
        uint32_t role = npu_sh.role_id[hart_id];
        int is_encap = (op == 0u || op == 2u || op == 4u);
        int is_decap = (op == 1u || op == 3u || op == 5u);

        if (role == NPU_ROLE_TUNNEL_DECAP && is_encap)
            return NPU_RPC_ENOTSUP;
        if (role == NPU_ROLE_TUNNEL && is_decap)
            return NPU_RPC_ENOTSUP;
    }
#endif
    switch (op) {
    case 0u:
        rc = npu_vxlan_encap(pkt->data, 128u, pkt->len, t->mtu, &t->vxlan);
        if (rc < 0) {
            if (rc == NPU_TUN_ERR_MTU)
                t->stats.mtu_errors++;
            else
                t->stats.room_errors++;
            return NPU_RPC_EINVAL;
        }
        pkt->data -= NPU_VXLAN_HDR_LEN;
        pkt->len = (uint16_t)rc;
        t->stats.encap_ok++;
        return NPU_RPC_OK;
    case 1u:
        rc = npu_vxlan_decap(pkt->data, pkt->len, &t->vxlan, &stripped);
        if (rc < 0) {
            t->stats.fmt_errors++;
            return NPU_RPC_EINVAL;
        }
        pkt->data += stripped;
        pkt->len = (uint16_t)rc;
        t->stats.decap_ok++;
        return NPU_RPC_OK;
    case 2u:
        rc = npu_srv6_encap(pkt->data, 128u, pkt->len, t->mtu, &t->srv6);
        if (rc < 0) {
            if (rc == NPU_TUN_ERR_MTU)
                t->stats.mtu_errors++;
            else
                t->stats.room_errors++;
            return NPU_RPC_EINVAL;
        }
        pkt->data -= (NPU_SRV6_TOTAL(t->srv6.nsegs) - 14u);
        pkt->len = (uint16_t)rc;
        t->stats.encap_ok++;
        return NPU_RPC_OK;
    case 3u:
        rc = npu_srv6_decap(pkt->data, pkt->len, &stripped);
        if (rc < 0) {
            t->stats.fmt_errors++;
            return NPU_RPC_EINVAL;
        }
        pkt->data += stripped;
        pkt->len = (uint16_t)rc;
        t->stats.decap_ok++;
        return NPU_RPC_OK;
    case 4u:
        rc = npu_mapt_encap(pkt->data, 128u, pkt->len, t->mtu, &t->mapt);
        if (rc < 0) {
            if (rc == NPU_TUN_ERR_MTU)
                t->stats.mtu_errors++;
            else
                t->stats.room_errors++;
            return NPU_RPC_EINVAL;
        }
        pkt->data -= (NPU_MAPT_HDR_LEN - 14u);
        pkt->len = (uint16_t)rc;
        t->stats.encap_ok++;
        return NPU_RPC_OK;
    case 5u:
        rc = npu_mapt_decap(pkt->data, pkt->len, &t->mapt, &stripped);
        if (rc < 0) {
            t->stats.fmt_errors++;
            return NPU_RPC_EINVAL;
        }
        pkt->data += stripped;
        pkt->len = (uint16_t)rc;
        t->stats.decap_ok++;
        return NPU_RPC_OK;
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static const struct npu_hart_app tunnel_app = {
    .name = "tunnel",
    .preferred_hart = 5,
    .mbox_func_id = AIROHA_MFUNC_TUNNEL,
    .init = tunnel_init,
    .on_mbox = tunnel_on_mbox,
    .on_packet = tunnel_on_packet,
    .poll_tick = 0,
};
NPU_APP_EXPORT(tunnel, &tunnel_app);
