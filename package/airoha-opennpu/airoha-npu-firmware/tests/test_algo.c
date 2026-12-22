/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Host-side algorithm tests for the OpenNPU micro-apps: tunnel transforms,
 * SQM FQ-CoDel/WRR/shaper, DBA assistance reports, M2U rewrite and WFO
 * station queue limit/CoDel.  No firmware/MMIO code is involved.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "algo_tunnel.h"
#include "algo_sqm.h"
#include "algo_dba.h"
#include "algo_m2u.h"
#include "algo_wfo.h"
#include "algo_dpi.h"
#include "algo_tr471.h"
#include "algo_tcn.h"
#include "npu_sched.h"
#include "npu_ppe_compat.h"
#include "npu_bridge.h"
#include "npu_shared.h"
#include "npu_app.h"
#include "wfo_layout.h"

static int failures;
static int checks;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* ------------------------------------------------------------------ */
static void test_vxlan(void)
{
    uint8_t buf[2048];
    uint8_t inner[512];
    uint32_t i;
    struct npu_tunnel_vxlan_cfg cfg;
    int n;
    uint32_t stripped = 0;

    memset(buf, 0, sizeof(buf));
    memset(&cfg, 0, sizeof(cfg));
    memset(inner, 0, sizeof(inner));
    for (i = 0; i < 6; i++) { cfg.dst_mac[i] = (uint8_t)(0x10 + i); cfg.src_mac[i] = (uint8_t)(0x20 + i); }
    cfg.src_ip = 0xC0A80101u; /* 192.168.1.1 */
    cfg.dst_ip = 0xC0A80102u;
    cfg.src_port = 49152;
    cfg.dst_port = 4789;
    cfg.vni = 0x123456;
    cfg.ttl = 64;
    /* inner Ethernet + IPv4 + UDP payload */
    memset(inner, 0, sizeof(inner));
    for (i = 0; i < 12; i++) inner[i] = (uint8_t)(0x30 + i);
    put16(inner + 12, 0x0800);
    inner[14] = 0x45;
    put16(inner + 16, 20 + 8 + 16);
    inner[23] = 17;
    put32(inner + 26, 0x0A000001u);
    put32(inner + 30, 0x0A000002u);
    put16(inner + 24, npu_ip_checksum(inner + 14, 20));
    put16(inner + 34, 1000);
    put16(inner + 36, 2000);
    put16(inner + 38, 24);
    for (i = 0; i < 16; i++) inner[42 + i] = (uint8_t)i;
    memcpy(buf + 128, inner, 58);

    n = npu_vxlan_encap(buf + 128, 128, 58, 1500, &cfg);
    CHECK(n == 58 + 50);
    {
        uint8_t *f = buf + 128 - 50;
        CHECK(f[12] == 0x08 && f[13] == 0x00);
        CHECK(f[23] == 17);
        CHECK(f[34] == 0xC0 && f[35] == 0x00); /* src port 49152 */
        CHECK(f[36] == 0x12 && f[37] == 0xB5); /* dst port 4789 */
        CHECK(f[42] == 0x08);
        CHECK(f[46] == 0x12 && f[47] == 0x34 && f[48] == 0x56);
        CHECK(npu_ip_checksum(f + 14, 20) == 0);
        CHECK(memcmp(f + 50, inner, 58) == 0);
        CHECK(npu_vxlan_decap(f, (uint32_t)n, &cfg, &stripped) == 58);
        CHECK(stripped == 50);
        CHECK(memcmp(f + 50, inner, 58) == 0);
    }
    CHECK(npu_vxlan_encap(buf + 128, 128, 58, 100, &cfg) == NPU_TUN_ERR_MTU);
}

static void test_srv6(void)
{
    uint8_t buf[2048];
    struct npu_tunnel_srv6_cfg cfg;
    uint32_t i;
    int n;
    uint32_t stripped = 0;
    uint32_t hdr = NPU_SRV6_TOTAL(4);

    memset(buf, 0, sizeof(buf));
    memset(&cfg, 0, sizeof(cfg));
    for (i = 0; i < 6; i++) { cfg.dst_mac[i] = (uint8_t)i; cfg.src_mac[i] = (uint8_t)(0x80 + i); }
    for (i = 0; i < 16; i++) {
        cfg.src_ip6[i] = (uint8_t)(0x60 + i);
        cfg.dst_ip6[i] = (uint8_t)(0x70 + i);
        cfg.segs[0][i] = (uint8_t)(0x11 + i);
        cfg.segs[1][i] = (uint8_t)(0x22 + i);
        cfg.segs[2][i] = (uint8_t)(0x33 + i);
        cfg.segs[3][i] = (uint8_t)(0x44 + i);
    }
    cfg.nsegs = 4;
    cfg.hop_limit = 64;
    cfg.flow_label = 0x12345;
    /* inner IPv4 ethernet frame */
    uint8_t inner[64];
    memset(inner, 0, sizeof(inner));
    for (i = 0; i < 12; i++) inner[i] = (uint8_t)(0x40 + i);
    put16(inner + 12, 0x0800);
    inner[14] = 0x45;
    put16(inner + 16, 40);
    inner[23] = 17;
    memcpy(buf + 128, inner, 40);

    n = npu_srv6_encap(buf + 128, 128, 40, 1500, &cfg);
    CHECK(n == (int)((40 - 14) + hdr));
    CHECK(hdr == 126);
    {
        uint8_t *f = buf + 128 - (hdr - 14);
        uint8_t *ip6 = f + 14;
        uint8_t *srh = ip6 + 40;
        CHECK(f[12] == 0x86 && f[13] == 0xdd);
        CHECK((ip6[0] >> 4) == 6);
        CHECK(ip6[6] == 43);
        CHECK(memcmp(ip6 + 24, cfg.segs[0], 16) == 0);
        CHECK(srh[0] == 4);  /* inner IPv4 */
        CHECK(srh[1] == 8);  /* (8 + 64)/8 - 1 */
        CHECK(srh[2] == 4);  /* SRH routing type */
        CHECK(srh[3] == 3);  /* segments left */
        CHECK(srh[4] == 3);
        CHECK(memcmp(srh + 8, cfg.segs[3], 16) == 0);       /* Segment List[0] */
        CHECK(memcmp(srh + 8 + 48, cfg.segs[0], 16) == 0);  /* Segment List[3] */
        CHECK(memcmp(f + hdr, inner + 14, 40 - 14) == 0);
        CHECK(npu_srv6_decap(f, (uint32_t)n, &stripped) == 40 - 14);
        CHECK(stripped == hdr);
        CHECK(memcmp(f + stripped, inner + 14, 40 - 14) == 0);
        /* Verify SRH routing-type check rejects non-4 type even when NH==4. */
        srh[2] = 0;
        CHECK(npu_srv6_decap(f, (uint32_t)n, &stripped) == NPU_TUN_ERR_FORMAT);
        srh[2] = 4;
    }
    memcpy(buf + 128, inner, 40);
    CHECK(npu_srv6_encap(buf + 128, 128, 40, 100, &cfg) == NPU_TUN_ERR_MTU);
    cfg.nsegs = 5;
    CHECK(npu_srv6_encap(buf + 128, 128, 40, 1500, &cfg) == NPU_TUN_ERR_EINVAL);
}

static void test_mapt(void)
{
    uint8_t buf[1024];
    struct npu_tunnel_mapt_cfg cfg;
    uint8_t inner[64];
    uint32_t i;
    int n;
    uint32_t stripped = 0;

    memset(buf, 0, sizeof(buf));
    memset(&cfg, 0, sizeof(cfg));
    for (i = 0; i < 8; i++) { cfg.src_prefix[i] = (uint8_t)(0x20 + i); cfg.dst_prefix[i] = (uint8_t)(0x30 + i); }
    for (i = 0; i < 6; i++) { cfg.src_mac[i] = (uint8_t)i; cfg.dst_mac[i] = (uint8_t)(0x90 + i); }
    cfg.hop_limit = 64;
    memset(inner, 0, sizeof(inner));
    for (i = 0; i < 12; i++) inner[i] = (uint8_t)(0x50 + i);
    put16(inner + 12, 0x0800);
    inner[14] = 0x45;
    put16(inner + 16, 40);
    inner[23] = 17;
    put32(inner + 26, 0x0A010203u);
    put32(inner + 30, 0x0A040506u);
    put16(inner + 24, npu_ip_checksum(inner + 14, 20));
    memcpy(buf + 128, inner, 40);

    n = npu_mapt_encap(buf + 128, 128, 40, 1500, &cfg);
    CHECK(n == (40 - 14) + 54);
    {
        uint8_t *f = buf + 128 - (54 - 14);
        uint8_t *ip6 = f + 14;
        CHECK(f[12] == 0x86 && f[13] == 0xdd);
        CHECK(ip6[6] == 4);
        CHECK(memcmp(ip6 + 8, cfg.src_prefix, 8) == 0);
        CHECK(memcmp(ip6 + 24, cfg.dst_prefix, 8) == 0);
        CHECK(ip6[16] == 0x0A && ip6[17] == 0x01 && ip6[18] == 0x02 && ip6[19] == 0x03);
        CHECK(ip6[32] == 0x0A && ip6[35] == 0x06);
        CHECK(npu_mapt_decap(f, (uint32_t)n, &cfg, &stripped) == 40 - 14);
        CHECK(stripped == 54);
        CHECK(memcmp(f + stripped, inner + 14, 40 - 14) == 0);
    }
    memcpy(buf + 128, inner, 40);
    CHECK(npu_mapt_encap(buf + 128, 128, 40, 79, &cfg) == NPU_TUN_ERR_MTU);
}

/* ------------------------------------------------------------------ */
static void test_sqm_basic(void)
{
    struct npu_sqm s;
    struct npu_sqm_out out;
    uint32_t i;
    int seen[64];

    memset(seen, 0, sizeof(seen));
    for (i = 0; i < 500; i++) {
        uint8_t a[4] = { 10, 0, 0, (uint8_t)i };
        uint8_t b[4] = { 10, 0, 1, 1 };
        uint32_t h = npu_flow_hash(17, a, b, 1000, 2000, 0x1234);
        uint32_t idx = npu_flow_index(h);
        CHECK(idx < NPU_SQM_FLOWS);
        seen[idx] = 1;
    }
    {
        int distinct = 0;
        for (i = 0; i < 64; i++) distinct += seen[i];
        CHECK(distinct > 8);
    }

    npu_sqm_init(&s, 5000, 100000, 1514, 0, 64, 8);
    CHECK(npu_sqm_enqueue(&s, 0x111, 500, 3, 0) == NPU_SQM_OK);
    CHECK(npu_sqm_enqueue(&s, 0x222, 400, 3, 0) == NPU_SQM_OK);
    CHECK(s.total_pkts == 2);
    CHECK(npu_sqm_dequeue(&s, 0, &out) == 1);
    CHECK(out.cookie == 0x111 && out.len == 500 && out.flow == 3);
    CHECK(npu_sqm_dequeue(&s, 0, &out) == 1);
    CHECK(out.cookie == 0x222);
    CHECK(npu_sqm_dequeue(&s, 0, &out) == 0);
}

static void test_sqm_codel(void)
{
    struct npu_sqm s;
    struct npu_sqm_out out;

    npu_sqm_init(&s, 5000, 100000, 1514, 0, 64, 8);
    CHECK(npu_sqm_enqueue(&s, 1, 1500, 0, 0) == NPU_SQM_OK);
    CHECK(npu_sqm_enqueue(&s, 2, 1500, 0, 6000) == NPU_SQM_OK);       /* above, no drop */
    CHECK(s.flows[0].codel.first_above_us == 106000);
    CHECK(npu_sqm_enqueue(&s, 3, 1500, 0, 106000) == NPU_SQM_OK);     /* enter dropping */
    CHECK(s.flows[0].codel.dropping == 1);
    CHECK(npu_sqm_enqueue(&s, 4, 1500, 0, 206000) == NPU_SQM_DROP_AQM);
    CHECK(s.flows[0].codel.count >= 2);
    CHECK(s.aqm_drops == 1);
    CHECK(npu_sqm_dequeue(&s, 0, &out) == 1);
    (void)out;
}

static void test_sqm_wrr(void)
{
    struct npu_sqm s;
    struct npu_sqm_out out;
    uint32_t weights[NPU_SQM_CLASSES] = { 1, 3, 1, 1, 1, 1, 1, 1 };
    uint32_t i, f, c0 = 0, c1 = 0;

    npu_sqm_init(&s, 1000000, 1000000, 1000, 0, 1000, 8);
    npu_sqm_set_weights(&s, weights);
    /* 16 packets in class 0 (flows 0 and 8), 16 in class 1 (flows 1 and 9). */
    for (f = 0; f < 2; f++) {
        uint32_t flow0 = f * 8u;
        uint32_t flow1 = 1u + f * 8u;

        for (i = 0; i < 8; i++) {
            CHECK(npu_sqm_enqueue(&s, (flow0 << 8) | i, 500, flow0, 0) == NPU_SQM_OK);
            CHECK(npu_sqm_enqueue(&s, (flow1 << 8) | i, 500, flow1, 0) == NPU_SQM_OK);
        }
    }
    for (i = 0; i < 16; i++) {
        CHECK(npu_sqm_dequeue(&s, 0, &out) == 1);
        if (out.class_id == 0) c0++;
        else if (out.class_id == 1) c1++;
    }
    CHECK(c0 == 4 && c1 == 12);
}

static void test_sqm_shaper(void)
{
    struct npu_sqm s;
    struct npu_sqm_out out;
    uint32_t i, flow;
    int sent = 0;

    npu_sqm_init(&s, 1000000, 1000000, 1500, 8000000, 256, 8);
    for (flow = 0; flow < 8; flow++) {
        for (i = 0; i < 8; i++) {
            CHECK(npu_sqm_enqueue(&s, (flow << 8) | i, 1500, flow * 8u, 0) == NPU_SQM_OK);
        }
    }
    for (i = 0; i < 40; i++) {
        if (npu_sqm_dequeue(&s, 0, &out) == 1)
            sent++;
        else
            break;
    }
    CHECK(sent == 21); /* floor(32768 / 1500) */
    CHECK(npu_sqm_dequeue(&s, 0, &out) == 0);
    CHECK(npu_sqm_dequeue(&s, 1000, &out) == 1);  /* 1268 + 1000 bytes */
    CHECK(npu_sqm_dequeue(&s, 1000, &out) == 0);  /* 768 bytes left */
    CHECK(npu_sqm_dequeue(&s, 2000, &out) == 1);  /* 768 + 1000 bytes */
}

/* ------------------------------------------------------------------ */
static void test_dba(void)
{
    struct npu_dba_waterline wl[32];
    struct npu_dba_report rep[32];
    struct npu_dba_ctrl ctrl;
    uint32_t words[8];
    uint32_t active;
    uint32_t i;

    memset(wl, 0, sizeof(wl));
    memset(words, 0, sizeof(words));
    memset(&ctrl, 0, sizeof(ctrl));
    wl[0].valid = NPU_DBA_WATERLINE_MAGIC;
    wl[0].backlog_bytes = 1000;
    wl[0].min_grant_bytes = 100;
    wl[1].valid = NPU_DBA_WATERLINE_MAGIC;
    wl[1].backlog_bytes = 3000;
    wl[1].min_grant_bytes = 0;
    for (i = 0; i < 8; i++)
        words[i] = 0xFFFFFFFFu; /* all queues empty by default */
    words[0] = 0xFFFFFEFCu; /* ch0 byte 0xFC => queues 0/1 busy; ch1 0xFE => q0 busy */
    active = npu_dba_compute(wl, words, 1, 0x1234, 2000, 7, rep, &ctrl);
    CHECK(active == 2);
    CHECK(rep[0].valid && rep[1].valid);
    CHECK(rep[0].tcont == 0 && rep[1].tcont == 1);
    CHECK(rep[0].nonempty_mask == 0x03);
    CHECK(rep[1].nonempty_mask == 0x01);
    CHECK(rep[0].demand_bytes == 1000 && rep[1].demand_bytes == 3000);
    CHECK(rep[0].grant_bytes <= rep[0].demand_bytes);
    CHECK(rep[1].grant_bytes <= rep[1].demand_bytes);
    CHECK(rep[0].grant_bytes + rep[1].grant_bytes <= 2000);
    CHECK(rep[0].grant_bytes >= 100);
    CHECK(ctrl.seq == 7 && ctrl.lmg_free == 0x1234);
    CHECK(ctrl.total_demand == 4000);
    CHECK(rep[0].flags & NPU_DBA_REP_HOST_WL);
    CHECK(rep[0].flags & NPU_DBA_REP_HW_SAMPLE);

    /* Channel 2 shows queue activity but the host supplied no byte count. */
    words[0] = 0xFFFEFEFCu; /* ch2 byte = 0xFE */
    active = npu_dba_compute(wl, words, 1, 0, 0, 8, rep, &ctrl);
    CHECK(active == 3);
    CHECK(rep[2].valid == 0);
    CHECK(rep[2].flags & NPU_DBA_REP_UNMEASURED);

    /* Budget 0: grant = demand. */
    active = npu_dba_compute(wl, words, 1, 0, 0, 9, rep, &ctrl);
    CHECK(active == 3);
    CHECK(rep[0].grant_bytes == 1000 && rep[1].grant_bytes == 3000);
    (void)i;
}

/* ------------------------------------------------------------------ */
static void test_m2u(void)
{
    uint8_t frame[128];
    struct npu_m2u_sub sub;
    uint32_t i;

    memset(frame, 0, sizeof(frame));
    memset(&sub, 0, sizeof(sub));
    for (i = 0; i < 6; i++) frame[i] = (uint8_t)(0x01 + i);
    put16(frame + 12, 0x8100);
    put16(frame + 14, 0xA064); /* PCP 5, DEI 0, VID 100 */
    put16(frame + 16, 0x0800);
    frame[18] = 0x45;
    put16(frame + 20, 28);
    frame[27] = 17;
    put32(frame + 30, 0xE0000001u);
    put32(frame + 34, 0xE0000002u);
    put16(frame + 28, npu_ip_checksum(frame + 18, 20));
    sub.valid = 1;
    sub.group_id = 55;
    for (i = 0; i < 6; i++) sub.dst_mac[i] = (uint8_t)(0xA0 + i);
    sub.dst_fport = 3;
    sub.vlan_mode = 1;
    sub.vlan_id = 0x12Cu;
    sub.flags = NPU_M2U_F_REWRITE_IP;
    sub.ipv4_dst = 0x0A000001u;

    CHECK(npu_m2u_sub_matches(&sub, 55) == 1);
    CHECK(npu_m2u_sub_matches(&sub, 56) == 0);
    CHECK(npu_m2u_rewrite_frame(frame, 48, &sub) == NPU_M2U_OK);
    CHECK(frame[0] == 0xA0 && frame[5] == 0xA5);
    CHECK(frame[14] == 0xA1 && frame[15] == 0x2C); /* PCP preserved, VID 0x12C */
    CHECK(frame[16] == 0x08 && frame[17] == 0x00);
    CHECK(frame[34] == 0x0A && frame[35] == 0 && frame[36] == 0 && frame[37] == 1);
    CHECK(npu_ip_checksum(frame + 18, 20) == 0);
}

/* ------------------------------------------------------------------ */
static void test_wfo(void)
{
    struct npu_wfo_site site;
    int rc;

    memset(&site, 0, sizeof(site));
    site.valid = 1;
    site.flags = WFO_SITE_F_VALID | WFO_SITE_F_LIMIT_EN;
    site.limit_frames = 4;
    site.sent = 5;
    site.done = 1;
    rc = npu_wfo_site_decide(&site, 1500, 1000);
    CHECK(rc == WFO_DECIDE_DROP_LIMIT);
    CHECK(site.limit_drops == 1);

    memset(&site, 0, sizeof(site));
    site.valid = 1;
    site.flags = WFO_SITE_F_VALID | WFO_SITE_F_DELAY_EN;
    site.delay_us = 10000;
    site.min_q = 32;
    site.interval_us = 100000;
    site.small_len = 256;
    site.sent = 64;
    site.done = 0;
    site.oldest_us = 1000;
    rc = npu_wfo_site_decide(&site, 1500, 12000);   /* above target, arm */
    CHECK(rc == WFO_DECIDE_PASS);
    CHECK(site.first_above_us == 112000);
    rc = npu_wfo_site_decide(&site, 1500, 112000);  /* enter dropping */
    CHECK(rc == WFO_DECIDE_PASS);
    CHECK(site.dropping == 1 && site.count == 1);
    rc = npu_wfo_site_decide(&site, 1500, 212000);  /* first drop */
    CHECK(rc == WFO_DECIDE_DROP_AQM);
    CHECK(site.count == 2 && site.aqm_drops == 1);
    rc = npu_wfo_site_decide(&site, 100, 312000);   /* small frame exempt */
    CHECK(rc == WFO_DECIDE_PASS);
    rc = npu_wfo_site_decide(&site, 1500, 312000);  /* next drop schedule */
    CHECK(rc == WFO_DECIDE_DROP_AQM);

    /* Frame target alone can arm the standing queue. */
    memset(&site, 0, sizeof(site));
    site.valid = 1;
    site.flags = WFO_SITE_F_VALID | WFO_SITE_F_TARGET_EN;
    site.target_frames = 4;
    site.interval_us = 50000;
    site.sent = 10;
    site.done = 5;
    CHECK(npu_wfo_site_decide(&site, 1500, 1000) == WFO_DECIDE_PASS);
    CHECK(site.first_above_us == 51000);
    CHECK(npu_wfo_site_decide(&site, 1500, 51000) == WFO_DECIDE_PASS);
    CHECK(npu_wfo_site_decide(&site, 1500, 101000) == WFO_DECIDE_DROP_AQM);
}

/* ------------------------------------------------------------------ */
/* AN7552 2-hart shared-hart on_packet dispatch tests                */
struct dispatch_probe {
    int tunnel_calls;
    int m2u_calls;
    int sqm_calls;
    int m2u_enabled;
    uint16_t m2u_group;
};

static struct dispatch_probe g_probe;

static int probe_tunnel_on_packet(uint32_t hart_id, struct npu_pkt_desc *pkt)
{
    (void)hart_id;
    g_probe.tunnel_calls++;
    if ((pkt->tunnel_id & 0x0fu) <= 5u) {
        pkt->len = (uint16_t)(pkt->len + 50u);
        return NPU_RPC_OK;
    }
    return NPU_RPC_ENOTSUP;
}

static int probe_m2u_on_packet(uint32_t hart_id, struct npu_pkt_desc *pkt)
{
    struct npu_m2u_sub sub;

    (void)hart_id;
    g_probe.m2u_calls++;
    if (!g_probe.m2u_enabled)
        return NPU_RPC_ENOTSUP;
    memset(&sub, 0, sizeof(sub));
    sub.valid = 1;
    sub.group_id = g_probe.m2u_group;
    if (!npu_m2u_sub_matches(&sub, pkt->stag_or_gem))
        return NPU_RPC_ENOTSUP;
    return NPU_RPC_OK;
}

static int probe_sqm_on_packet(uint32_t hart_id, struct npu_pkt_desc *pkt)
{
    (void)hart_id;
    (void)pkt;
    g_probe.sqm_calls++;
    return NPU_RPC_OK;
}

static void test_dispatch_an7552(void)
{
    static const struct npu_hart_app t_app = { .name = "tunnel", .on_packet = probe_tunnel_on_packet };
    static const struct npu_hart_app m_app = { .name = "m2u", .on_packet = probe_m2u_on_packet };
    static const struct npu_hart_app s_app = { .name = "sqm", .on_packet = probe_sqm_on_packet };
    const struct npu_hart_app *apps[3] = { &t_app, &m_app, &s_app };
    uint8_t buf[256];
    struct npu_pkt_desc pkt;
    int rc;

    memset(buf, 0, sizeof(buf));

    /* Case 1: Tunnel frame claimed -> m2u and sqm MUST NOT run. */
    memset(&g_probe, 0, sizeof(g_probe));
    g_probe.m2u_enabled = 1;
    g_probe.m2u_group = 55;
    memset(&pkt, 0, sizeof(pkt));
    pkt.data = buf + 128;
    pkt.len = 64;
    pkt.tunnel_id = 0; /* VXLAN encap */
    pkt.stag_or_gem = 55;
    rc = npu_dispatch_packet(apps, 3, 1, &pkt);
    CHECK(rc == NPU_RPC_OK);
    CHECK(pkt.len == 114);
    CHECK(g_probe.tunnel_calls == 1);
    CHECK(g_probe.m2u_calls == 0);
    CHECK(g_probe.sqm_calls == 0);

    /* Case 2: Non-tunnel, matching M2U frame -> claimed by m2u; sqm skipped. */
    memset(&g_probe, 0, sizeof(g_probe));
    g_probe.m2u_enabled = 1;
    g_probe.m2u_group = 55;
    memset(&pkt, 0, sizeof(pkt));
    pkt.data = buf + 128;
    pkt.len = 64;
    pkt.tunnel_id = 0x0f; /* non-tunnel */
    pkt.stag_or_gem = 55;
    rc = npu_dispatch_packet(apps, 3, 1, &pkt);
    CHECK(rc == NPU_RPC_OK);
    CHECK(g_probe.tunnel_calls == 1);
    CHECK(g_probe.m2u_calls == 1);
    CHECK(g_probe.sqm_calls == 0);

    /* Case 3: Non-tunnel, unmatched M2U frame -> ENOTSUP falls through to sqm. */
    memset(&g_probe, 0, sizeof(g_probe));
    g_probe.m2u_enabled = 1;
    g_probe.m2u_group = 55;
    memset(&pkt, 0, sizeof(pkt));
    pkt.data = buf + 128;
    pkt.len = 64;
    pkt.tunnel_id = 0x0f;
    pkt.stag_or_gem = 99;
    rc = npu_dispatch_packet(apps, 3, 1, &pkt);
    CHECK(rc == NPU_RPC_OK);
    CHECK(g_probe.tunnel_calls == 1);
    CHECK(g_probe.m2u_calls == 1);
    CHECK(g_probe.sqm_calls == 1);

    /* Case 4: M2U disabled -> returns ENOTSUP and falls through to sqm. */
    memset(&g_probe, 0, sizeof(g_probe));
    g_probe.m2u_enabled = 0;
    g_probe.m2u_group = 55;
    memset(&pkt, 0, sizeof(pkt));
    pkt.data = buf + 128;
    pkt.len = 64;
    pkt.tunnel_id = 0x0f;
    pkt.stag_or_gem = 55;
    rc = npu_dispatch_packet(apps, 3, 1, &pkt);
    CHECK(rc == NPU_RPC_OK);
    CHECK(g_probe.tunnel_calls == 1);
    CHECK(g_probe.m2u_calls == 1);
    CHECK(g_probe.sqm_calls == 1);

    /* Case 5: Only tunnel & m2u present, no match -> returns ENOTSUP. */
    memset(&g_probe, 0, sizeof(g_probe));
    g_probe.m2u_enabled = 1;
    g_probe.m2u_group = 55;
    memset(&pkt, 0, sizeof(pkt));
    pkt.data = buf + 128;
    pkt.len = 64;
    pkt.tunnel_id = 0x0f;
    pkt.stag_or_gem = 77;
    rc = npu_dispatch_packet(apps, 2, 1, &pkt);
    CHECK(rc == NPU_RPC_ENOTSUP);
    CHECK(g_probe.tunnel_calls == 1);
    CHECK(g_probe.m2u_calls == 1);
}

_Static_assert(NPU_SHMEM_OFF_WFO_SITES == WFO_SHMEM_SITES_OFF, "layout sync");
_Static_assert(NPU_SHMEM_OFF_WFO_TX_RING == WFO_SHMEM_TX_RING_OFF, "layout sync");
_Static_assert(NPU_SHMEM_OFF_WFO_RX_RING == WFO_SHMEM_RX_RING_OFF, "layout sync");
_Static_assert(NPU_SHMEM_OFF_WFO_CTRL == WFO_SHMEM_CTRL_OFF, "layout sync");

/* ------------------------------------------------------------------ */
static uint16_t build_tls_client_hello(uint8_t *buf, const char *sni,
                                       int add_dummy_ext)
{
    uint16_t slen = (uint16_t)strlen(sni);
    uint16_t sni_ext_len = (uint16_t)(2u + 3u + slen);
    uint16_t dummy_len = add_dummy_ext ? 8u : 0u; /* type(2)+len(2)+data(4) */
    uint16_t exts_len = (uint16_t)(dummy_len + 4u + sni_ext_len);
    uint16_t hs_body_len = (uint16_t)(2u + 32u + 1u + 2u + 2u + 1u + 1u + 2u + exts_len);
    uint16_t rec_len = (uint16_t)(4u + hs_body_len);
    uint32_t p = 0;

    buf[p++] = 0x16; /* Handshake */
    buf[p++] = 0x03; /* TLS 1.2 record */
    buf[p++] = 0x03;
    put16(buf + p, rec_len); p += 2;
    buf[p++] = 0x01; /* ClientHello */
    buf[p++] = 0x00;
    put16(buf + p, hs_body_len); p += 2;
    buf[p++] = 0x03; buf[p++] = 0x03; /* legacy_version */
    memset(buf + p, 0xAB, 32); p += 32; /* random */
    buf[p++] = 0; /* session_id len */
    put16(buf + p, 2); p += 2; /* cipher_suites len */
    put16(buf + p, 0x1301); p += 2;
    buf[p++] = 1; /* compression_methods len */
    buf[p++] = 0;
    put16(buf + p, exts_len); p += 2;
    if (add_dummy_ext) {
        put16(buf + p, 0x0017); p += 2; /* extended_master_secret */
        put16(buf + p, 4); p += 2;
        put32(buf + p, 0x01020304u); p += 4;
    }
    put16(buf + p, 0x0000); p += 2; /* server_name */
    put16(buf + p, sni_ext_len); p += 2;
    put16(buf + p, (uint16_t)(3u + slen)); p += 2;
    buf[p++] = 0x00; /* host_name */
    put16(buf + p, slen); p += 2;
    memcpy(buf + p, sni, slen); p += slen;
    return (uint16_t)p;
}

static void add_dpi_rule(struct npu_dpi_ctx *ctx, const char *pat,
                         uint8_t grp, uint8_t cos, uint8_t flags, int expect)
{
    struct airoha_npu_dpi_rule_req req;

    memset(&req, 0, sizeof(req));
    req.grp_id = grp;
    req.cos = cos;
    req.flags = flags;
    req.pattern_len = (uint8_t)strlen(pat);
    memcpy(req.pattern, pat, req.pattern_len);
    CHECK(npu_dpi_add_rule(ctx, &req) == expect);
}

static void test_dpi(void)
{
    static struct npu_dpi_ctx ctx;
    uint8_t buf[256];
    char host[AIROHA_NPU_DPI_HOST_LEN];
    uint8_t hlen = 0;
    uint16_t n;
    struct airoha_npu_dpi_pkt_req req;
    struct airoha_npu_dpi_pkt_rsp rsp;
    struct airoha_npu_dpi_audit_event ev;
    struct airoha_npu_dpi_audit_drain_rsp drain;
    uint32_t i;

    npu_dpi_init(&ctx, 1u);
    CHECK(ctx.stats.hart_id == 1u);
    CHECK(ctx.stats.max_rules == AIROHA_NPU_DPI_MAX_RULES);

    /* TLS ClientHello SNI (preceded by another extension, mixed case). */
    n = build_tls_client_hello(buf, "CDN.Video.Example.COM", 1);
    CHECK(npu_dpi_parse_tls_sni(buf, n, host, &hlen) == 1);
    CHECK(hlen == strlen("cdn.video.example.com"));
    CHECK(strcmp(host, "cdn.video.example.com") == 0);

    /* Truncated TLS record length (sample cut off after SNI) still parses. */
    put16(buf + 3, (uint16_t)(n + 100));
    CHECK(npu_dpi_parse_tls_sni(buf, n, host, &hlen) == 1);
    CHECK(strcmp(host, "cdn.video.example.com") == 0);

    /* Truncated before SNI finishes or invalid record header rejected. */
    CHECK(npu_dpi_parse_tls_sni(buf, (uint16_t)(n - 3), host, &hlen) == 0);
    CHECK(npu_dpi_parse_tls_sni(buf, 8, host, &hlen) == 0);
    buf[0] = 0x17;
    CHECK(npu_dpi_parse_tls_sni(buf, n, host, &hlen) == 0);

    /* Oversized SNI (> 63 bytes) rejected cleanly. */
    n = build_tls_client_hello(buf,
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.com", 0);
    CHECK(npu_dpi_parse_tls_sni(buf, n, host, &hlen) == 0);

    /* HTTP Host parsing: case-insensitive header, whitespace, :port strip. */
    {
        const char *http1 = "GET /index.html HTTP/1.1\r\n"
                            "User-Agent: test\r\n"
                            "hOsT: \t Sub.Example.ORG:8080 \r\n\r\n";
        const char *http2 = "CONNECT Api.Test.IO:443 HTTP/1.1\r\n"
                            "HOST: Api.Test.IO:443\r\n\r\n";
        const char *http3 = "PATCH /x HTTP/1.1\nHost: MyHost.Local\n\n";
        const char *http_nohost = "POST /api HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
        const char *not_http = "FOO /bar HTTP/1.1\r\nHost: bad.example\r\n\r\n";

        CHECK(npu_dpi_parse_http_host((const uint8_t *)http1, (uint16_t)strlen(http1), host, &hlen) == 1);
        CHECK(strcmp(host, "sub.example.org") == 0 && hlen == 15);
        CHECK(npu_dpi_parse_http_host((const uint8_t *)http2, (uint16_t)strlen(http2), host, &hlen) == 1);
        CHECK(strcmp(host, "api.test.io") == 0);
        CHECK(npu_dpi_parse_http_host((const uint8_t *)http3, (uint16_t)strlen(http3), host, &hlen) == 1);
        CHECK(strcmp(host, "myhost.local") == 0);
        CHECK(npu_dpi_parse_http_host((const uint8_t *)http_nohost, (uint16_t)strlen(http_nohost), host, &hlen) == 0);
        CHECK(npu_dpi_parse_http_host((const uint8_t *)not_http, (uint16_t)strlen(not_http), host, &hlen) == 0);
    }

    /* P2P / BT / DHT / uTP / STUN detectors. */
    {
        const char *bt = "\x13" "BitTorrent protocol\x00\x00\x00\x00";
        const char *dht_a = "d1:ad2:id20:abcdefghij0123456789e1:q4:pinge";
        const char *dht_r = "d1:rd2:id20:0123456789abcdefghije1:t2:aae";
        const char *dht_q = "d1:qd2:id20:xyz123e1:q9:find_nodee";
        uint8_t utp[20];
        uint8_t stun[20];

        CHECK(npu_dpi_detect_p2p_stun(6, (const uint8_t *)bt, 24) == AIROHA_NPU_DPI_L7_BT_PEER);
        CHECK(npu_dpi_detect_p2p_stun(17, (const uint8_t *)bt, 24) == AIROHA_NPU_DPI_L7_UNKNOWN);
        CHECK(npu_dpi_detect_p2p_stun(6, (const uint8_t *)"\x13" "NotTorrent", 11) == AIROHA_NPU_DPI_L7_UNKNOWN);

        CHECK(npu_dpi_detect_p2p_stun(17, (const uint8_t *)dht_a, (uint16_t)strlen(dht_a)) == AIROHA_NPU_DPI_L7_BT_DHT);
        CHECK(npu_dpi_detect_p2p_stun(17, (const uint8_t *)dht_r, (uint16_t)strlen(dht_r)) == AIROHA_NPU_DPI_L7_BT_DHT);
        CHECK(npu_dpi_detect_p2p_stun(17, (const uint8_t *)dht_q, (uint16_t)strlen(dht_q)) == AIROHA_NPU_DPI_L7_BT_DHT);

        memset(utp, 0, sizeof(utp));
        utp[0] = (4u << 4) | 1u; /* ST_SYN, v1 */
        utp[1] = 0u;
        put32(utp + 12, 65536u); /* wnd_size */
        CHECK(npu_dpi_detect_p2p_stun(17, utp, 20) == AIROHA_NPU_DPI_L7_BT_UTP);
        put32(utp + 12, 0u);
        put16(utp + 16, 123u); /* seq_nr only */
        CHECK(npu_dpi_detect_p2p_stun(17, utp, 20) == AIROHA_NPU_DPI_L7_BT_UTP);
        put16(utp + 16, 0u);
        CHECK(npu_dpi_detect_p2p_stun(17, utp, 20) == AIROHA_NPU_DPI_L7_UNKNOWN);

        memset(stun, 0, sizeof(stun));
        stun[0] = 0x00; stun[1] = 0x01; /* Binding Request */
        stun[4] = 0x21; stun[5] = 0x12; stun[6] = 0xA4; stun[7] = 0x42;
        CHECK(npu_dpi_detect_p2p_stun(17, stun, 20) == AIROHA_NPU_DPI_L7_STUN);
        stun[0] = 0x80; /* invalid top 2 bits */
        CHECK(npu_dpi_detect_p2p_stun(17, stun, 20) == AIROHA_NPU_DPI_L7_UNKNOWN);
    }

    /* Domain suffix boundary, longest-match, exact flag, and BT flag. */
    add_dpi_rule(&ctx, "Example.COM", 1, 2, 0, 0);
    add_dpi_rule(&ctx, "video.example.com", 2, 5, 0, 0);
    add_dpi_rule(&ctx, "exact.example.com", 3, 6, AIROHA_NPU_DPI_RULE_F_EXACT, 0);
    add_dpi_rule(&ctx, "tracker.p2p.test", 4, 1, AIROHA_NPU_DPI_RULE_F_BT, 0);
    CHECK(ctx.stats.active_rules == 4u);

    {
        const struct npu_dpi_rule *r;

        r = npu_dpi_match_rule(&ctx, "example.com", 11);
        CHECK(r && r->grp_id == 1 && r->cos == 2);
        r = npu_dpi_match_rule(&ctx, "www.example.com", 15);
        CHECK(r && r->grp_id == 1);
        r = npu_dpi_match_rule(&ctx, "notexample.com", 14);
        CHECK(r == NULL);
        r = npu_dpi_match_rule(&ctx, "cdn.video.example.com", 21);
        CHECK(r && r->grp_id == 2 && r->cos == 5);
        r = npu_dpi_match_rule(&ctx, "exact.example.com", 17);
        CHECK(r && r->grp_id == 3 && r->cos == 6);
        r = npu_dpi_match_rule(&ctx, "sub.exact.example.com", 21);
        CHECK(r && r->grp_id == 1); /* exact didn't match; suffix example.com did */
    }

    /* Classify packet with audit flag folding into audit bucket. */
    memset(&req, 0, sizeof(req));
    req.ip_proto = 6;
    req.flags = AIROHA_NPU_DPI_PKT_F_AUDIT;
    req.src_mac[0] = 0xAA; req.src_mac[5] = 0x01;
    req.pkt_bytes = 1200;
    req.payload_len = build_tls_client_hello(req.payload, "a.tracker.p2p.test", 0);
    npu_dpi_classify_pkt(&ctx, &req, 100u, &rsp);
    CHECK(rsp.matched == 1 && rsp.l7_proto == AIROHA_NPU_DPI_L7_TLS_SNI);
    CHECK(rsp.grp_id == 4 && rsp.cos == 1);
    CHECK(rsp.flags == ((1u << 0) | (1u << 1) | (1u << 2)));
    CHECK(ctx.stats.pkts_classified == 1u);
    CHECK(ctx.stats.tls_sni_hits == 1u);
    CHECK(ctx.stats.rule_matches == 1u);
    CHECK(ctx.stats.audit_buckets_active == 1u);

    /* Duplicate/update existing rule & capacity check (64 rules max). */
    add_dpi_rule(&ctx, "example.com", 9, 3, 0, 0);
    CHECK(ctx.stats.active_rules == 4u);
    {
        const struct npu_dpi_rule *r = npu_dpi_match_rule(&ctx, "example.com", 11);
        CHECK(r && r->grp_id == 9 && r->cos == 3);
    }
    npu_dpi_clear_rules(&ctx);
    CHECK(ctx.stats.active_rules == 0u);
    for (i = 0; i < AIROHA_NPU_DPI_MAX_RULES; i++) {
        char pat[32];
        snprintf(pat, sizeof(pat), "r%u.test.local", i);
        add_dpi_rule(&ctx, pat, (uint8_t)i, 1, 0, 0);
    }
    CHECK(ctx.stats.active_rules == AIROHA_NPU_DPI_MAX_RULES);
    add_dpi_rule(&ctx, "overflow.test.local", 1, 1, 0, -2);

    /* Audit aggregation, LRU eviction at 64 buckets, and paginated drain. */
    npu_dpi_init(&ctx, 1u);
    for (i = 0; i < AIROHA_NPU_DPI_MAX_BUCKETS; i++) {
        memset(&ev, 0, sizeof(ev));
        ev.mac[0] = 0x02;
        ev.mac[5] = (uint8_t)i;
        ev.grp_id = (uint8_t)(i & 7u);
        ev.l7_proto = AIROHA_NPU_DPI_L7_TLS_SNI;
        ev.rx_bytes = 100u + i;
        ev.tx_bytes = 200u + i;
        ev.hits = 1u;
        ev.ts_sec = 1000u + i; /* bucket 0 has oldest ts (1000) */
        npu_dpi_audit_ingest(&ctx, &ev);
    }
    CHECK(ctx.stats.audit_buckets_active == 64u);
    CHECK(ctx.stats.audit_bucket_evictions == 0u);

    /* Refresh bucket 0 so bucket 1 becomes LRU (ts=1001). */
    memset(&ev, 0, sizeof(ev));
    ev.mac[0] = 0x02; ev.mac[5] = 0; ev.grp_id = 0;
    ev.l7_proto = AIROHA_NPU_DPI_L7_HTTP_HOST;
    ev.rx_bytes = 50u; ev.tx_bytes = 60u; ev.hits = 2u; ev.ts_sec = 5000u;
    npu_dpi_audit_ingest(&ctx, &ev);
    CHECK(ctx.stats.audit_buckets_active == 64u);
    CHECK(ctx.stats.audit_bucket_evictions == 0u);

    /* 65th distinct bucket MUST evict bucket 1 (ts=1001). */
    memset(&ev, 0, sizeof(ev));
    ev.mac[0] = 0x02; ev.mac[5] = 0xFE; ev.grp_id = 42u;
    ev.l7_proto = AIROHA_NPU_DPI_L7_BT_DHT;
    ev.rx_bytes = 777u; ev.tx_bytes = 888u; ev.hits = 5u; ev.ts_sec = 6000u;
    npu_dpi_audit_ingest(&ctx, &ev);
    CHECK(ctx.stats.audit_buckets_active == 64u);
    CHECK(ctx.stats.audit_bucket_evictions == 1u);

    {
        uint32_t idx = 0u, total = 0u, pages = 0u;
        int saw_b0 = 0, saw_b1 = 0, saw_b65 = 0;

        while (idx < AIROHA_NPU_DPI_MAX_BUCKETS) {
            npu_dpi_audit_drain(&ctx, idx, &drain);
            CHECK(drain.total_active == 64u);
            CHECK(drain.returned > 0u && drain.returned <= AIROHA_NPU_DPI_AUDIT_DRAIN_MAX);
            for (i = 0; i < drain.returned; i++) {
                const struct airoha_npu_dpi_audit_bucket *b = &drain.buckets[i];
                if (b->mac[5] == 0 && b->grp_id == 0) {
                    saw_b0 = 1;
                    CHECK(b->rx_bytes == 150u && b->tx_bytes == 260u && b->hits == 3u);
                    CHECK(b->last_ts == 5000u && b->l7_proto == AIROHA_NPU_DPI_L7_HTTP_HOST);
                }
                if (b->mac[5] == 1 && b->grp_id == 1)
                    saw_b1 = 1;
                if (b->mac[5] == 0xFE && b->grp_id == 42u) {
                    saw_b65 = 1;
                    CHECK(b->rx_bytes == 777u && b->tx_bytes == 888u && b->hits == 5u);
                }
            }
            total += drain.returned;
            idx = drain.next_idx;
            pages++;
            CHECK(pages <= 12u);
        }
        CHECK(total == 64u);
        CHECK(pages == 11u); /* ceil(64 / 6) */
        CHECK(saw_b0 == 1);
        CHECK(saw_b1 == 0);
        CHECK(saw_b65 == 1);
        CHECK(ctx.stats.audit_drains == 11u);
    }

    /* Reset stats clears counters and audit buckets while preserving active_rules & hart_id. */
    add_dpi_rule(&ctx, "keep.me", 1, 1, 0, 0);
    npu_dpi_reset_stats(&ctx);
    CHECK(ctx.stats.audit_drains == 0u);
    CHECK(ctx.stats.audit_bucket_evictions == 0u);
    CHECK(ctx.stats.active_rules == 1u);
    CHECK(ctx.stats.audit_buckets_active == 0u);
    CHECK(ctx.stats.hart_id == 1u);
    npu_dpi_audit_drain(&ctx, 0u, &drain);
    CHECK(drain.total_active == 0u && drain.returned == 0u);
}

static void test_silicon_align_dualpi2_tr471(void)
{
    /* 1. Verify silicon mailbox func_id bits [14:11] */
    union airoha_npu_mbox_arg arg;
    arg.raw = 0u;
    arg.bits.block_mode = 1u;
    arg.bits.static_buff = 1u;
    arg.bits.func_id = AIROHA_MFUNC_TR471;
    CHECK(((arg.raw >> 11) & 0xFu) == AIROHA_MFUNC_TR471);
    CHECK((arg.raw & (1u << 0)) != 0u);
    CHECK((arg.raw & (1u << 5)) != 0u);

    /* 2. Verify Bridge 16-bit inline patch word encoding */
    CHECK(npu_bridge_encode_patch(14u, 0x4503u) == 0xC00E4503u);

    /* 3. Verify RFC 9332 DualPI2 L4S ECN ramp & IPv4/IPv6 CE header patch */
    {
        struct npu_dualpi2 dp;
        uint8_t ip4_frame[64];
        uint8_t ip6_frame[64];
        uint16_t poff[2], pval[2];
        uint32_t i, l4s_marks = 0u, cls_marks = 0u;
        int np;

        npu_dualpi2_init(&dp);
        dp.enabled = 1u;
        /* Drive queue above target (2000 descriptors * 12 us = 24 ms > 15 ms) */
        for (i = 0u; i < 40u; i++)
            npu_dualpi2_pi_update(&dp, 2000u, (i + 1u) * 16000u);
        CHECK(dp.prob_q16 > 1000u);

        for (i = 0u; i < 1000u; i++) {
            if (npu_dualpi2_eval_ecn(&dp, 1u) == NPU_DUALPI2_ACT_MARK_CE)
                l4s_marks++;
            if (npu_dualpi2_eval_ecn(&dp, 2u) == NPU_DUALPI2_ACT_MARK_CE)
                cls_marks++;
        }
        /* L4S linear ramp p_L = k*p marks strictly more frequently than Classic p^2 */
        CHECK(l4s_marks > cls_marks);

        /* IPv4 ECT(1) frame -> 2 inline patches (ToS->CE + RFC 1624 csum) */
        memset(ip4_frame, 0, sizeof(ip4_frame));
        put16(ip4_frame + 12, 0x0800u);
        ip4_frame[14] = 0x45u;
        ip4_frame[15] = 0x01u; /* ECT(1) */
        put16(ip4_frame + 16, 40u);
        ip4_frame[22] = 64u;
        ip4_frame[23] = 6u;
        put16(ip4_frame + 24, npu_ip_checksum(ip4_frame + 14, 20));
        np = npu_dualpi2_build_ce_patches(ip4_frame, 64u, poff, pval);
        CHECK(np == 2);
        CHECK(poff[0] == 14u && pval[0] == 0x4503u);
        CHECK(poff[1] == 24u);
        ip4_frame[poff[0]] = (uint8_t)(pval[0] >> 8);
        ip4_frame[poff[0] + 1] = (uint8_t)(pval[0] & 0xFFu);
        ip4_frame[poff[1]] = (uint8_t)(pval[1] >> 8);
        ip4_frame[poff[1] + 1] = (uint8_t)(pval[1] & 0xFFu);
        CHECK(npu_ip_checksum(ip4_frame + 14, 20) == 0u);

        /* IPv6 ECT(1) frame -> 1 inline patch (TC ECN bits -> CE) */
        memset(ip6_frame, 0, sizeof(ip6_frame));
        put16(ip6_frame + 12, 0x86DDu);
        ip6_frame[14] = 0x60u;
        ip6_frame[15] = 0x10u; /* ECT(1) in bits [5:4] */
        np = npu_dualpi2_build_ce_patches(ip6_frame, 64u, poff, pval);
        CHECK(np == 1);
        CHECK(poff[0] == 14u && pval[0] == 0x6030u);
    }

    /* 4. Verify 10G TR-471 UDP generator pacing, loss/OOO, and OWDV */
    {
        struct npu_tr471_state st;
        struct airoha_npu_tr471_cfg cfg;
        struct airoha_npu_tr471_stats stats;
        uint32_t sent = 0u;
        uint64_t cyc;

        memset(&cfg, 0, sizeof(cfg));
        cfg.rate_mbps = 10000u; /* 10 Gbps */
        cfg.payload_bytes = 1400u;
        cfg.duration_ms = 100u;
        cfg.flags = 3u;

        npu_tr471_init(&st, 800u);
        CHECK(npu_tr471_start(&st, &cfg, 0ULL) == 0);
        /* Advance 1 ms (800,000 cycles at 800 MHz) in 10 us steps */
        for (cyc = 0ULL; cyc <= 800000ULL; cyc += 8000ULL)
            sent += npu_tr471_tx_due(&st, cyc, 64u);
        /* 10 Gbps / (1442B * 8) * 1ms ~= 866 packets */
        CHECK(sent >= 840u && sent <= 890u);

        /* RX sequence + loss + OOO + OWDV checks */
        npu_tr471_rx_ingest(&st, 1u, 1400u, 1000u, 1100u); /* delay 100 -> base */
        npu_tr471_rx_ingest(&st, 2u, 1400u, 1010u, 1130u); /* delay 120 -> owdv 20 */
        npu_tr471_rx_ingest(&st, 4u, 1400u, 1030u, 1180u); /* seq 3 lost, owdv 50 */
        npu_tr471_rx_ingest(&st, 3u, 1400u, 1020u, 1140u); /* seq 3 OOO recovers loss, owdv 20 */
        npu_tr471_get_stats(&st, 800000ULL, 4u, &stats);
        CHECK(stats.tx_pkts == sent);
        CHECK(stats.rx_pkts == 4u);
        CHECK(stats.rx_lost == 0u);
        CHECK(stats.rx_ooo == 1u);
        CHECK(stats.owdv_min_us == 0u && stats.owdv_max_us == 50u);
        CHECK(stats.achieved_mbps >= 9500u && stats.achieved_mbps <= 10500u);
    }
}

static void test_sched_and_tcn(void)
{
    /* 1. Scheduler worker selection under realistic AN7581 asymmetric load. */
    {
        uint32_t busy[8] = { 0u, 0u, 0u, 837u, 2u, 796u, 0u, 214u };
        struct npu_sched_select_in in;
        uint32_t rr = 1u;
        uint32_t seen_mask = 0u;
        uint32_t i;

        memset(&in, 0, sizeof(in));
        in.mode = AIROHA_NPU_SCHED_MODE_AUTO;
        in.active_harts = 8u;
        in.worker_mask = 0xFFu;
        in.online_mask = 0xFFu;
        in.hot_thresh_x10 = 650u;
        in.exclude_hart = AIROHA_NPU_MAX_HARTS;
        in.busy_pct_x10 = busy;

        for (i = 0u; i < 8u; i++) {
            uint32_t h;

            in.rr_cursor = rr;
            h = npu_sched_select_worker(&in, &rr);
            CHECK(h != 0u && h != 3u && h != 5u && h != 7u);
            seen_mask |= (1u << h);
        }
        /* All four near-idle slave harts (1, 2, 4, 6) share pooled jobs. */
        CHECK(seen_mask == ((1u << 1) | (1u << 2) | (1u << 4) | (1u << 6)));

        /* Migration excludes the hot/spilling hart. */
        in.rr_cursor = 1u;
        in.exclude_hart = 1u;
        CHECK(npu_sched_select_worker(&in, &rr) == 2u);

        /* Offline harts are skipped cleanly. */
        in.exclude_hart = AIROHA_NPU_MAX_HARTS;
        in.online_mask = (1u << 0) | (1u << 3) | (1u << 5) | (1u << 7);
        in.rr_cursor = 1u;
        CHECK(npu_sched_select_worker(&in, &rr) == 7u);

        /* All slaves hot -> falls back to cool Hart 0. */
        busy[7] = 700u;
        CHECK(npu_sched_select_worker(&in, &rr) == 0u);

        /* PINNED mode always stays on Hart 0. */
        in.mode = AIROHA_NPU_SCHED_MODE_PINNED;
        in.online_mask = 0xFFu;
        CHECK(npu_sched_select_worker(&in, &rr) == 0u);
    }

    /* 2. Q16/Q15 sigmoid LUT monotonicity and symmetry. */
    {
        uint16_t s_neg = npu_tcn_sigmoid_q16_to_q15(-2 * NPU_TCN_Q16_ONE);
        uint16_t s_zero = npu_tcn_sigmoid_q16_to_q15(0);
        uint16_t s_pos = npu_tcn_sigmoid_q16_to_q15(2 * NPU_TCN_Q16_ONE);

        CHECK(s_zero == 16384u);
        CHECK(s_neg < s_zero && s_zero < s_pos);
        CHECK(s_neg + s_pos >= 32767u && s_neg + s_pos <= 32769u);
        CHECK(npu_tcn_sigmoid_q16_to_q15(-12 * NPU_TCN_Q16_ONE) <= 20u);
        CHECK(npu_tcn_sigmoid_q16_to_q15(12 * NPU_TCN_Q16_ONE) >= 32748u);
    }

    /* 3. Pure-integer Q16 1D-TCN inference, SGD convergence, and CBF breaker. */
    {
        static struct npu_tcn_engine eng;
        uint16_t idle_x[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH];
        uint16_t cong_x[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH];
        uint16_t short_in[3][NPU_TCN_IN_CH];
        uint16_t padded[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH];
        struct npu_tcn_pred_q16 p_idle, p_cong, p_brk;
        struct npu_tcn_sample_q15 smp;
        struct npu_tcn_cache_q16 c0, c1;
        int32_t err_before, err_after;
        uint32_t i;

        npu_tcn_engine_init(&eng);
        CHECK(npu_tcn_weights_valid(&eng.w[0]) == 1);

        npu_tcn_build_selftest_inputs(idle_x, cong_x);
        npu_tcn_predict_cbf(&eng.w[0], 0u, idle_x, 10u, &eng.infer_cache, &p_idle);
        npu_tcn_predict_cbf(&eng.w[0], 0u, cong_x, 10u, &eng.infer_cache, &p_cong);

        /* Pretrained Q16 model matches FP32 selftest thresholds cleanly. */
        CHECK(p_idle.risk_q15 < 8192u);   /* < 0.25 */
        CHECK(p_cong.risk_q15 > 24576u);  /* > 0.75 */
        CHECK(p_idle.factor_q16 > p_cong.factor_q16);
        CHECK(p_idle.eff_weight > p_cong.eff_weight);
        CHECK(p_idle.factor_q16 >= NPU_TCN_CBF_MIN_Q16 && p_idle.factor_q16 <= NPU_TCN_CBF_MAX_Q16);
        CHECK(p_cong.factor_q16 >= NPU_TCN_CBF_MIN_Q16 && p_cong.factor_q16 <= NPU_TCN_CBF_MAX_Q16);
        CHECK(p_idle.formula_fallback == 0u && p_cong.formula_fallback == 0u);

        /* Left-padding check for short (< 16) sequences. */
        memset(short_in, 0, sizeof(short_in));
        short_in[0][0] = 4096u;
        short_in[1][0] = 8192u;
        short_in[2][0] = 16384u;
        npu_tcn_pad_sequence(short_in, 3u, padded);
        CHECK(padded[0][0] == 4096u && padded[13][0] == 4096u);
        CHECK(padded[14][0] == 8192u && padded[15][0] == 16384u);

        /* Online Q16 SGD reduces error on a shifted target while staying bounded. */
        memcpy(smp.x_q15, idle_x, sizeof(smp.x_q15));
        smp.y_q15[0] = 26214u; /* 0.80 */
        smp.y_q15[1] = 6554u;  /* 0.20 */
        npu_tcn_forward_q16(&eng.w[1], smp.x_q15, &c0);
        err_before = (int32_t)smp.y_q15[0] - (int32_t)c0.y_q15[0];
        if (err_before < 0) err_before = -err_before;
        for (i = 0u; i < 60u; i++) {
            npu_tcn_sgd_step_q16(&eng.w[1], &smp,
                                 NPU_TCN_DEFAULT_LR_Q16 * 4,
                                 NPU_TCN_DEFAULT_L2_Q16,
                                 &eng.train_scratch);
        }
        CHECK(npu_tcn_weights_valid(&eng.w[1]) == 1);
        npu_tcn_forward_q16(&eng.w[1], smp.x_q15, &c1);
        err_after = (int32_t)smp.y_q15[0] - (int32_t)c1.y_q15[0];
        if (err_after < 0) err_after = -err_after;
        CHECK(err_after < err_before);

        /* CBF Layer 3 MAE circuit breaker trips on sustained drift & recovers. */
        for (i = 0u; i < 25u; i++)
            npu_tcn_observe_q15(&eng, idle_x, 32768u, 0u, 1);
        CHECK(eng.ring_count == 25u);
        CHECK(eng.breaker_tripped == 1u);

        /* Fallback formula when tripped: 1.0 - 0.5*drtt - 0.5*loss. */
        npu_tcn_predict_cbf(&eng.w[0], eng.breaker_tripped, cong_x, 10u,
                            &eng.infer_cache, &p_brk);
        CHECK(p_brk.formula_fallback == 1u && p_brk.breaker_tripped == 1u);
        CHECK(p_brk.factor_q16 >= NPU_TCN_CBF_MIN_Q16 && p_brk.factor_q16 <= NPU_TCN_CBF_MAX_Q16);

        /* Feed matching labels so rolling MAE cools below recovery threshold. */
        for (i = 0u; i < 30u; i++)
            npu_tcn_observe_q15(&eng, idle_x, p_idle.risk_q15, p_idle.stability_q15, 1);
        CHECK(eng.breaker_tripped == 0u);
    }
}

static uint32_t g_ppe1_data[20];
static uint32_t g_ppe2_data[20];
static uint32_t g_ppe1_last_ctrl;
static uint32_t g_ppe2_last_ctrl;
static uint32_t g_ppe_commits;
static uint32_t g_ppe_src_entry[20];

static uint32_t mock_ppe_r32(uint32_t addr)
{
    (void)addr;
    return 0u; /* bit 31 clear -> commit complete */
}

static void mock_ppe_w32(uint32_t addr, uint32_t val)
{
    if (addr >= (uint32_t)AIROHA_FE_PPE1_SRAM_DATA &&
        addr < (uint32_t)AIROHA_FE_PPE1_SRAM_DATA + 80u) {
        g_ppe1_data[(addr - (uint32_t)AIROHA_FE_PPE1_SRAM_DATA) >> 2] = val;
    } else if (addr >= (uint32_t)AIROHA_FE_PPE2_SRAM_DATA &&
               addr < (uint32_t)AIROHA_FE_PPE2_SRAM_DATA + 80u) {
        g_ppe2_data[(addr - (uint32_t)AIROHA_FE_PPE2_SRAM_DATA) >> 2] = val;
    } else if (addr == (uint32_t)AIROHA_FE_PPE1_SRAM_CTRL) {
        g_ppe1_last_ctrl = val;
        g_ppe_commits++;
    } else if (addr == (uint32_t)AIROHA_FE_PPE2_SRAM_CTRL) {
        g_ppe2_last_ctrl = val;
        g_ppe_commits++;
    }
}

static const void *mock_ppe_dma(uint32_t paddr)
{
    return (paddr == 0x88001000u) ? (const void *)g_ppe_src_entry : NULL;
}

static void test_ppe_compat(void)
{
    static const struct npu_ppe_host_ops ops = {
        .mmio_r32 = mock_ppe_r32,
        .mmio_w32 = mock_ppe_w32,
        .dma_ptr  = mock_ppe_dma,
    };
    struct npu_ppe_mbox_data msg;
    uint32_t i;

    npu_ppe_compat_set_host_ops(&ops);
    g_ppe_commits = 0u;
    for (i = 0u; i < 20u; i++)
        g_ppe_src_entry[i] = 0xAA000000u | i;

    /* 1. HWNAT_INIT */
    memset(&msg, 0, sizeof(msg));
    msg.func_type = NPU_OP_SET;
    msg.func_id = NPU_PPE_FUNC_HWNAT_INIT;
    msg.init_info.ppe_type = 3u;
    msg.init_info.wan_mode = 1u;
    CHECK(npu_ppe_compat_mbox(&msg, sizeof(msg)) == NPU_RPC_OK);
    CHECK(npu_ppe_compat_get_state()->initialized == 1u);

    /* 2. PPE1 80B indirect entry write + commit hash=42 */
    memset(&msg, 0, sizeof(msg));
    msg.func_type = NPU_OP_SET;
    msg.func_id = NPU_PPE_FUNC_API;
    msg.set_info.func_id = NPU_PPE_API_PPE1_SRAM_SET_ENTRY;
    msg.set_info.size = 80u;
    msg.set_info.data = 0x88001000u;
    CHECK(npu_ppe_compat_mbox(&msg, sizeof(msg)) == NPU_RPC_OK);
    CHECK(g_ppe1_data[0] == 0xAA000000u && g_ppe1_data[19] == 0xAA000013u);

    msg.set_info.func_id = NPU_PPE_API_SRAM_SET_VAL;
    msg.set_info.size = 4u;
    msg.set_info.data = 42u;
    CHECK(npu_ppe_compat_mbox(&msg, sizeof(msg)) == NPU_RPC_OK);
    CHECK(g_ppe1_last_ctrl == ((42u << 8) | 3u));

    /* 3. PPE2 80B indirect entry write + commit hash=8192+7 (routes to PPE2!) */
    msg.set_info.func_id = NPU_PPE_API_PPE2_SRAM_SET_ENTRY;
    msg.set_info.size = 80u;
    msg.set_info.data = 0x88001000u;
    CHECK(npu_ppe_compat_mbox(&msg, sizeof(msg)) == NPU_RPC_OK);
    CHECK(g_ppe2_data[19] == 0xAA000013u);

    msg.set_info.func_id = NPU_PPE_API_SRAM_SET_VAL;
    msg.set_info.size = 4u;
    msg.set_info.data = 8199u;
    CHECK(npu_ppe_compat_mbox(&msg, sizeof(msg)) == NPU_RPC_OK);
    CHECK(g_ppe2_last_ctrl == ((7u << 8) | 3u));

    /* 4. SRAM Reset (16384 entries across PPE1 + PPE2) */
    g_ppe_commits = 0u;
    msg.set_info.func_id = NPU_PPE_API_SRAM_RESET_VAL;
    msg.set_info.size = NPU_PPE_SRAM_TOTAL;
    CHECK(npu_ppe_compat_mbox(&msg, sizeof(msg)) == NPU_RPC_OK);
    CHECK(g_ppe_commits == NPU_PPE_SRAM_TOTAL);
    CHECK(g_ppe1_data[0] == 0u && g_ppe2_data[19] == 0u);

    /* 5. FLOW_STATS_SETUP returns valid ioremap address */
    memset(&msg, 0, sizeof(msg));
    msg.func_type = NPU_OP_SET;
    msg.func_id = NPU_PPE_FUNC_FLOW_STATS_SETUP;
    msg.stats_info.foe_stats_addr = 0x91000000u;
    CHECK(npu_ppe_compat_mbox(&msg, sizeof(msg)) == NPU_RPC_OK);
    CHECK(msg.stats_info.npu_stats_addr == 0x91000000u);

    /* 6. HWNAT_DEINIT */
    memset(&msg, 0, sizeof(msg));
    msg.func_type = NPU_OP_SET;
    msg.func_id = NPU_PPE_FUNC_HWNAT_DEINIT;
    CHECK(npu_ppe_compat_mbox(&msg, sizeof(msg)) == NPU_RPC_OK);
    CHECK(npu_ppe_compat_get_state()->initialized == 0u);
}

int main(void)
{
    test_vxlan();
    test_srv6();
    test_mapt();
    test_sqm_basic();
    test_sqm_codel();
    test_sqm_wrr();
    test_sqm_shaper();
    test_dba();
    test_m2u();
    test_wfo();
    test_dispatch_an7552();
    test_dpi();
    test_silicon_align_dualpi2_tr471();
    test_sched_and_tcn();
    test_ppe_compat();
    printf("test_algo: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
