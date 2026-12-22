/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * MFUNC_SQM: lightweight dual-hart FQ-CoDel + WRR/DRR + shaper micro-app.
 * Instance 0 (Uplink/WAN) binds to NPU_ROLE_SQM (hart 7 on AN7581);
 * instance 1 (Downlink/LAN) binds to NPU_ROLE_SQM_DL (hart 3 on AN7581).
 * Configuration is read from npu_shared.sqm_ctrl (host or mailbox).  The
 * queue stores descriptor copies in a small static table; drained frames are
 * emitted through the shared pkt_out ring.
 */
#include "npu_internal.h"
#include "npu_bridge.h"
#include "algo_sqm.h"

#define SQM_COOKIE_SLOTS   256u
#define SQM_DEQUEUE_BUDGET 16u
#define SQM_PROBE_COOKIE   0x50520000u

struct npu_sqm_inst {
    struct npu_sqm sqm;
    struct npu_dualpi2 l4s;
    struct npu_pkt_desc pkts[SQM_COOKIE_SLOTS];
    uint8_t cookie_used[SQM_COOKIE_SLOTS];
    struct airoha_npu_sqm_stats stats;
    uint32_t owner;
    uint8_t owner_set;
} __attribute__((aligned(64)));

static struct npu_sqm_inst g_sqm_inst[2] __attribute__((aligned(64)));
static uint32_t g_sqm_seed = 0x51a7c0deu;

static inline uint32_t sqm_dir(uint32_t hart_id)
{
    return (hart_id < NPU_HARTS_MAX &&
            npu_sh.role_id[hart_id] == NPU_ROLE_SQM_DL) ? 1u : 0u;
}

static void sqm_sync_config(uint32_t dir)
{
    const struct npu_sqm_ctrl *c = &npu_sh.sqm_ctrl;
    struct npu_sqm *s = &g_sqm_inst[dir].sqm;
    uint32_t i;

    if (c->magic != NPU_SQM_CTRL_MAGIC)
        return;
    if (c->target_us)
        s->target_us = c->target_us;
    if (c->interval_us)
        s->interval_us = c->interval_us;
    if (c->quantum_bytes)
        s->quantum = c->quantum_bytes;
    s->shaper_bps = c->shaper_bps;
    if (c->limit_pkts)
        s->limit_pkts = c->limit_pkts;
    {
        uint32_t fl = c->flow_limit_pkts ? c->flow_limit_pkts : NPU_SQM_QUEUE_CAP;

        s->flow_limit_pkts = fl > NPU_SQM_QUEUE_CAP ? NPU_SQM_QUEUE_CAP : fl;
    }
    for (i = 0; i < NPU_SQM_CLASSES; i++)
        s->weights[i] = c->weights[i] ? c->weights[i] : 1u;
}

static void sqm_defaults(void)
{
    struct npu_sqm_ctrl *c = &npu_sh.sqm_ctrl;
    uint32_t i;

    if (c->magic == NPU_SQM_CTRL_MAGIC)
        return;
    c->enabled = 1u;
    c->shaper_bps = 0u;
    c->quantum_bytes = 1514u;
    for (i = 0; i < 8u; i++)
        c->weights[i] = 1u;
    c->target_us = 5000u;
    c->interval_us = 100000u;
    c->limit_pkts = 256u;
    c->flow_limit_pkts = 8u;
    npu_fence_rw_w();
    c->magic = NPU_SQM_CTRL_MAGIC;
    npu_fence_rw_rw();
}

static int sqm_init(uint32_t hart_id)
{
    struct npu_sqm_inst *inst;
    uint32_t dir;
    uint32_t target_us = 5000u;
    uint32_t interval_us = 100000u;
    uint32_t quantum = 1514u;
    uint32_t shaper_bps = 0u;
    uint32_t limit_pkts = 256u;
    uint32_t flow_limit_pkts = 8u;

    if (hart_id >= NPU_HARTS_MAX)
        return NPU_RPC_EINVAL;
    dir = sqm_dir(hart_id);
    inst = &g_sqm_inst[dir];
    inst->owner = hart_id;
    inst->owner_set = 1u;
    memset(&inst->stats, 0, sizeof(inst->stats));
    memset(inst->cookie_used, 0, sizeof(inst->cookie_used));
    if (npu_sh.sqm_ctrl.magic == NPU_SQM_CTRL_MAGIC) {
        target_us = npu_sh.sqm_ctrl.target_us;
        interval_us = npu_sh.sqm_ctrl.interval_us;
        quantum = npu_sh.sqm_ctrl.quantum_bytes;
        shaper_bps = npu_sh.sqm_ctrl.shaper_bps;
        limit_pkts = npu_sh.sqm_ctrl.limit_pkts;
        flow_limit_pkts = npu_sh.sqm_ctrl.flow_limit_pkts;
    } else {
        sqm_defaults();
    }
    npu_sqm_init(&inst->sqm, target_us, interval_us, quantum, shaper_bps,
                 limit_pkts, flow_limit_pkts);
    npu_dualpi2_init(&inst->l4s);
    inst->stats.queue_cap = NPU_SQM_FLOWS * NPU_SQM_QUEUE_CAP;
    inst->stats.flow_queues = NPU_SQM_FLOWS;
    inst->stats.direction = dir;
    inst->stats.hart_id = hart_id;
    return NPU_RPC_OK;
}

static uint32_t sqm_pkt_flow(const struct npu_pkt_desc *pkt)
{
    const uint8_t *f = pkt->data;
    uint32_t len = pkt->len;
    uint32_t off = 12u;
    uint16_t ethertype;
    uint32_t l3;
    uint8_t src[4];
    uint8_t dst[4];

    if (f && len >= 14u) {
        ethertype = (uint16_t)(((uint16_t)f[12] << 8) | f[13]);
        if ((ethertype == 0x8100u || ethertype == 0x88a8u) && len >= 18u) {
            ethertype = (uint16_t)(((uint16_t)f[16] << 8) | f[17]);
            off = 16u;
        }
        l3 = off + 2u;
        if (ethertype == 0x0800u && len >= l3 + 20u && (f[l3] >> 4) == 4u) {
            uint32_t ihl = (uint32_t)(f[l3] & 0x0fu) * 4u;
            uint8_t proto = f[l3 + 9];
            uint16_t sport = 0;
            uint16_t dport = 0;

            for (uint32_t i = 0; i < 4u; i++) {
                src[i] = f[l3 + 12u + i];
                dst[i] = f[l3 + 16u + i];
            }
            if ((proto == 6u || proto == 17u) && ihl >= 20u &&
                len >= l3 + ihl + 4u) {
                sport = (uint16_t)(((uint16_t)f[l3 + ihl] << 8) |
                                   f[l3 + ihl + 1u]);
                dport = (uint16_t)(((uint16_t)f[l3 + ihl + 2u] << 8) |
                                   f[l3 + ihl + 3u]);
            }
            return npu_flow_hash(proto, src, dst, sport, dport, g_sqm_seed);
        }
    }
    src[0] = (uint8_t)(pkt->stag_or_gem >> 8);
    src[1] = (uint8_t)pkt->stag_or_gem;
    src[2] = pkt->channel;
    src[3] = pkt->src_fport;
    dst[0] = pkt->dst_fport;
    dst[1] = pkt->qid;
    dst[2] = pkt->tunnel_id;
    dst[3] = (uint8_t)(pkt->len >> 8);
    return npu_flow_hash(pkt->qid, src, dst, pkt->len, pkt->channel, g_sqm_seed);
}

static void sqm_fill_stats(uint32_t dir, uint32_t hart_id,
                           struct airoha_npu_sqm_stats *out)
{
    struct npu_sqm_inst *inst = &g_sqm_inst[dir];

    inst->stats.queue_len = inst->sqm.total_pkts;
    inst->stats.total_drops = inst->sqm.total_drops;
    inst->stats.aqm_drops = inst->sqm.aqm_drops;
    inst->stats.direction = dir;
    inst->stats.hart_id = hart_id;
    *out = inst->stats;
}

static int sqm_on_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;
    struct npu_sqm_inst *inst;
    uint32_t dir;

    if (!slot || len > sizeof(slot->payload) || hart_id >= NPU_HARTS_MAX)
        return NPU_RPC_EINVAL;
    dir = sqm_dir(hart_id);
    inst = &g_sqm_inst[dir];
    switch (slot->cmd_opcode) {
    case AIROHA_NPU_SQM_CMD_GET_STATS: {
        struct airoha_npu_sqm_stats *out =
            (struct airoha_npu_sqm_stats *)slot->payload;

        sqm_fill_stats(dir, hart_id, out);
        slot->payload_bytes = sizeof(*out);
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_SQM_CMD_RESET_STATS:
        memset(&inst->stats, 0, sizeof(inst->stats));
        inst->stats.queue_cap = NPU_SQM_FLOWS * NPU_SQM_QUEUE_CAP;
        inst->stats.flow_queues = NPU_SQM_FLOWS;
        inst->stats.direction = dir;
        inst->stats.hart_id = hart_id;
        inst->sqm.total_drops = 0u;
        inst->sqm.aqm_drops = 0u;
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    case AIROHA_NPU_SQM_CMD_SET_CONFIG: {
        struct npu_sqm_ctrl *in = (struct npu_sqm_ctrl *)slot->payload;

        if (len < sizeof(*in))
            return NPU_RPC_EINVAL;
        npu_sh.sqm_ctrl = *in;
        npu_sh.sqm_ctrl.magic = NPU_SQM_CTRL_MAGIC;
        sqm_sync_config(dir);
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_SQM_CMD_ENQUEUE_PROBE: {
        struct airoha_npu_sqm_probe_req req;
        struct airoha_npu_sqm_stats *out;
        uint32_t count;
        uint16_t pkt_len;
        uint32_t now;
        uint32_t i;
        uint32_t enq_ok = 0u;
        uint32_t probe_drained = 0u;
        uint32_t tries = 0u;

        if (len < sizeof(req))
            return NPU_RPC_EINVAL;
        memcpy(&req, slot->payload, sizeof(req));
        count = req.count;
        if (count < 1u)
            count = 1u;
        if (count > 16u)
            count = 16u;
        pkt_len = req.pkt_len ? req.pkt_len : 128u;
        sqm_sync_config(dir);
        now = npu_now_us();

        for (i = 0u; i < count; i++) {
            uint32_t hash = npu_flow_hash(req.proto, req.src_ip, req.dst_ip,
                                          (uint16_t)(req.sport + i),
                                          req.dport, g_sqm_seed);
            uint32_t flow = npu_flow_index(hash);
            int rc = npu_sqm_enqueue(&inst->sqm, SQM_PROBE_COOKIE | i,
                                     pkt_len, flow, now);

            if (rc == NPU_SQM_OK) {
                inst->stats.enqueued++;
                enq_ok++;
            } else if (rc == NPU_SQM_DROP_LIMIT) {
                inst->stats.drop_limit++;
            } else if (rc == NPU_SQM_DROP_FLOWLIM) {
                inst->stats.drop_flowlim++;
            } else if (rc == NPU_SQM_DROP_AQM) {
                inst->stats.drop_aqm++;
            }
        }
        while (probe_drained < enq_ok && tries++ < (enq_ok + SQM_DEQUEUE_BUDGET)) {
            struct npu_sqm_out dq;

            if (!npu_sqm_dequeue(&inst->sqm, now, &dq))
                break;
            if ((dq.cookie & 0xFFFF0000u) == SQM_PROBE_COOKIE) {
                inst->stats.dequeued++;
                inst->stats.emitted++;
                probe_drained++;
            } else if (dq.cookie < SQM_COOKIE_SLOTS &&
                       inst->cookie_used[dq.cookie]) {
                struct npu_pkt_desc pkt = inst->pkts[dq.cookie];

                inst->cookie_used[dq.cookie] = 0u;
                inst->stats.dequeued++;
                if (npu_pkt_emit_cookie(hart_id, &pkt, 0u) == 0)
                    inst->stats.emitted++;
                else
                    inst->stats.drop_ring++;
            }
        }
        out = (struct airoha_npu_sqm_stats *)slot->payload;
        sqm_fill_stats(dir, hart_id, out);
        slot->payload_bytes = sizeof(*out);
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_SQM_CMD_SET_L4S: {
        struct airoha_npu_l4s_cfg cfg;

        if (len < sizeof(cfg))
            return NPU_RPC_EINVAL;
        memcpy(&cfg, slot->payload, sizeof(cfg));
        inst->l4s.enabled = cfg.enabled ? 1u : 0u;
        if (cfg.target_us)
            inst->l4s.target_us = cfg.target_us;
        if (cfg.tupdate_us)
            inst->l4s.tupdate_us = cfg.tupdate_us;
        if (cfg.alpha_q16)
            inst->l4s.alpha_q16 = cfg.alpha_q16;
        if (cfg.beta_q16)
            inst->l4s.beta_q16 = cfg.beta_q16;
        if (cfg.k_factor)
            inst->l4s.k_factor = cfg.k_factor;
        if (cfg.qdepth_scale_us)
            inst->l4s.qdepth_scale_us = cfg.qdepth_scale_us;
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_SQM_CMD_GET_L4S_STATS: {
        struct airoha_npu_l4s_stats *out =
            (struct airoha_npu_l4s_stats *)slot->payload;

        out->l4s_pkts = inst->l4s.l4s_pkts;
        out->l4s_ce_marked = inst->l4s.l4s_ce_marked;
        out->classic_pkts = inst->l4s.classic_pkts;
        out->classic_marked = inst->l4s.classic_marked;
        out->last_qdepth = inst->l4s.last_qdepth;
        out->last_qdelay_us = inst->l4s.last_qdelay_us;
        out->prob_q16 = inst->l4s.prob_q16;
        out->bridge_patches = inst->l4s.bridge_patches;
        slot->payload_bytes = sizeof(*out);
        return NPU_RPC_OK;
    }
    default:
        return NPU_RPC_ENOTSUP;
    }
}

/* Sample live QDMA hardware queue occupancy (0x1FB55100 LAN / 0x1FB57100 WAN). */
static uint32_t sqm_sample_hw_qdepth(uint32_t dir)
{
    uintptr_t base = (dir == 1u) ? AIROHA_QDMA0_TXQ_DEPTH_BASE :
                                   AIROHA_QDMA1_TXQ_DEPTH_BASE;
    uint32_t w0 = npu_mmio_r32(base);
    uint32_t w1 = npu_mmio_r32(base + 4u);

    return (w0 & 0xFFFFu) + ((w0 >> 16) & 0xFFFFu) +
           (w1 & 0xFFFFu) + ((w1 >> 16) & 0xFFFFu);
}

static uint8_t sqm_extract_ecn(const uint8_t *f, uint32_t len)
{
    uint32_t off = 12u;
    uint16_t etype;
    uint32_t l3;

    if (!f || len < 34u)
        return 0u;
    etype = (uint16_t)(((uint16_t)f[off] << 8) | f[off + 1u]);
    while ((etype == 0x8100u || etype == 0x88A8u) && off + 6u <= len) {
        off += 4u;
        etype = (uint16_t)(((uint16_t)f[off] << 8) | f[off + 1u]);
    }
    l3 = off + 2u;
    if (etype == 0x0800u && len >= l3 + 20u && (f[l3] >> 4) == 4u)
        return f[l3 + 1u] & 0x03u;
    if (etype == 0x86DDu && len >= l3 + 40u && (f[l3] >> 4) == 6u)
        return (uint8_t)((f[l3 + 1u] >> 4) & 0x03u);
    return 0u;
}

static int sqm_on_packet(uint32_t hart_id, struct npu_pkt_desc *pkt)
{
    struct npu_sqm_inst *inst;
    uint32_t dir;
    uint32_t cookie = SQM_COOKIE_SLOTS;
    uint32_t i;
    uint32_t hash;
    uint32_t flow;
    int rc;
    uint32_t now = npu_now_us();

    if (!pkt || !pkt->data || hart_id >= NPU_HARTS_MAX)
        return NPU_RPC_EINVAL;
    dir = sqm_dir(hart_id);
    inst = &g_sqm_inst[dir];
    sqm_sync_config(dir);

    /*
     * Fast-path RFC 9332 DualPI2 L4S ECN marking when active:
     * updates probability from live QDMA queue depth and applies in-place
     * CE marking (zero copy; caller submits back through NPU Bridge).
     */
    if (inst->l4s.enabled) {
        uint8_t ecn = sqm_extract_ecn(pkt->data, pkt->len);
        int act = npu_dualpi2_eval_ecn(&inst->l4s, ecn);

        if (act == NPU_DUALPI2_ACT_MARK_CE) {
            uint16_t poff[2], pval[2];
            int np = npu_dualpi2_build_ce_patches(pkt->data, pkt->len,
                                                  poff, pval);
            int k;

            for (k = 0; k < np; k++) {
                pkt->data[poff[k]] = (uint8_t)(pval[k] >> 8);
                pkt->data[poff[k] + 1u] = (uint8_t)(pval[k] & 0xFFu);
            }
            inst->l4s.bridge_patches += (uint32_t)np;
        } else if (act == NPU_DUALPI2_ACT_DROP) {
            inst->stats.drop_aqm++;
            return NPU_RPC_EIO;
        }
        if (pkt->channel == NPU_BRIDGE_CH_LAN_L4S ||
            pkt->channel == NPU_BRIDGE_CH_WAN_L4S)
            return NPU_RPC_OK;
    }

    if (!npu_sh.sqm_ctrl.enabled) {
        inst->stats.disabled_pass++;
        npu_pkt_emit(hart_id, pkt);
        return NPU_RPC_OK;
    }
    for (i = 0; i < SQM_COOKIE_SLOTS; i++) {
        if (!inst->cookie_used[i]) {
            cookie = i;
            inst->cookie_used[i] = 1u;
            break;
        }
    }
    if (cookie == SQM_COOKIE_SLOTS) {
        inst->stats.drop_cookie++;
        return NPU_RPC_OK;
    }
    hash = sqm_pkt_flow(pkt);
    flow = npu_flow_index(hash);
    rc = npu_sqm_enqueue(&inst->sqm, cookie, pkt->len, flow, now);
    if (rc != NPU_SQM_OK) {
        inst->cookie_used[cookie] = 0u;
        if (rc == NPU_SQM_DROP_LIMIT)
            inst->stats.drop_limit++;
        else if (rc == NPU_SQM_DROP_FLOWLIM)
            inst->stats.drop_flowlim++;
        else if (rc == NPU_SQM_DROP_AQM)
            inst->stats.drop_aqm++;
        return NPU_RPC_OK;
    }
    inst->pkts[cookie] = *pkt;
    inst->stats.enqueued++;
    return NPU_RPC_OK;
}

static void sqm_poll(uint32_t hart_id)
{
    struct npu_sqm_inst *inst;
    uint32_t dir;
    uint32_t budget = SQM_DEQUEUE_BUDGET;
    uint32_t now;
    int did_work = 0;

    if (hart_id >= NPU_HARTS_MAX)
        return;
    dir = sqm_dir(hart_id);
    inst = &g_sqm_inst[dir];
    if (!inst->owner_set || inst->owner != hart_id)
        return;
    sqm_sync_config(dir);
    now = npu_now_us();
    if (inst->l4s.enabled)
        npu_dualpi2_pi_update(&inst->l4s, sqm_sample_hw_qdepth(dir), now);
    while (budget--) {
        struct npu_sqm_out out;

        if (!npu_sqm_dequeue(&inst->sqm, now, &out))
            break;
        did_work = 1;
        if (out.cookie < SQM_COOKIE_SLOTS && inst->cookie_used[out.cookie]) {
            struct npu_pkt_desc pkt = inst->pkts[out.cookie];

            inst->cookie_used[out.cookie] = 0u;
            inst->stats.dequeued++;
            if (npu_pkt_emit_cookie(hart_id, &pkt, 0u) == 0) {
                inst->stats.emitted++;
            } else {
                inst->stats.drop_ring++;
            }
        }
        now = npu_now_us();
    }
    if (did_work)
        npu_hart_mark_busy(hart_id);
}

static const struct npu_hart_app sqm_app = {
    .name = "sqm",
    .preferred_hart = 7,
    .mbox_func_id = AIROHA_MFUNC_SQM,
    .init = sqm_init,
    .on_mbox = sqm_on_mbox,
    .on_packet = sqm_on_packet,
    .poll_tick = sqm_poll,
};
NPU_APP_EXPORT(sqm, &sqm_app);
