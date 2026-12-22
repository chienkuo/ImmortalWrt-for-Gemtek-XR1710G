/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room VXLAN / 4-segment SRv6 / MAP-T header transforms and MTU
 * checks.  Written from the packet format specifications; no vendor
 * implementation code was used.
 */
#include "algo_tunnel.h"

static void bcopy(uint8_t *d, const uint8_t *s, uint32_t n)
{
    while (n--)
        *d++ = *s++;
}

static void bzero(uint8_t *d, uint32_t n)
{
    while (n--)
        *d++ = 0;
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

uint16_t npu_ip_checksum(const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t sum = 0;

    while (len > 1u) {
        sum += ((uint32_t)p[0] << 8) | (uint32_t)p[1];
        p += 2;
        len -= 2u;
    }
    if (len)
        sum += (uint32_t)p[0] << 8;
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)~sum;
}

static uint32_t csum_add(uint32_t sum, const uint8_t *p, uint32_t len)
{
    while (len > 1u) {
        sum += ((uint32_t)p[0] << 8) | (uint32_t)p[1];
        p += 2;
        len -= 2u;
    }
    if (len)
        sum += (uint32_t)p[0] << 8;
    return sum;
}

static uint16_t csum_fold(uint32_t sum)
{
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)sum;
}

static void put_eth(uint8_t *out, const uint8_t dst[6], const uint8_t src[6],
                    uint16_t ethertype)
{
    bcopy(out, dst, 6);
    bcopy(out + 6, src, 6);
    put_be16(out + 12, ethertype);
}

int npu_vxlan_encap(uint8_t *frame, uint32_t room, uint32_t len, uint32_t mtu,
                    const struct npu_tunnel_vxlan_cfg *cfg)
{
    uint32_t total = len + NPU_VXLAN_HDR_LEN;
    uint32_t udp_len;
    uint32_t sum;
    uint8_t *out;
    uint8_t *udp;
    uint16_t csum;

    if (!frame || !cfg || len == 0u || room < NPU_VXLAN_HDR_LEN)
        return NPU_TUN_ERR_ROOM;
    if (total > mtu)
        return NPU_TUN_ERR_MTU;
    out = frame - NPU_VXLAN_HDR_LEN;
    put_eth(out, cfg->dst_mac, cfg->src_mac, 0x0800u);

    /* IPv4 20 bytes at out + 14 */
    out[14] = 0x45;
    out[15] = 0x00;
    put_be16(out + 16, (uint16_t)(20u + 8u + 8u + len));
    put_be16(out + 18, 0x0000u);
    put_be16(out + 20, 0x4000u); /* DF */
    out[22] = cfg->ttl ? cfg->ttl : 64u;
    out[23] = 17u;
    put_be16(out + 24, 0x0000u);
    put_be32(out + 26, cfg->src_ip);
    put_be32(out + 30, cfg->dst_ip);
    put_be16(out + 24, npu_ip_checksum(out + 14, 20u));

    /* UDP 8 bytes at out + 34, VXLAN 8 bytes at out + 42 */
    udp = out + 34;
    udp_len = 8u + 8u + len;
    put_be16(udp + 0, cfg->src_port);
    put_be16(udp + 2, cfg->dst_port ? cfg->dst_port : 4789u);
    put_be16(udp + 4, (uint16_t)udp_len);
    put_be16(udp + 6, 0x0000u);
    out[42] = 0x08u; /* VXLAN I flag */
    out[43] = 0;
    out[44] = 0;
    out[45] = 0;
    out[46] = (uint8_t)(cfg->vni >> 16);
    out[47] = (uint8_t)(cfg->vni >> 8);
    out[48] = (uint8_t)cfg->vni;
    out[49] = 0;

    /* UDP checksum over pseudo-header, UDP header, VXLAN and inner frame */
    sum = (cfg->src_ip >> 16) + (cfg->src_ip & 0xffffu);
    sum += (cfg->dst_ip >> 16) + (cfg->dst_ip & 0xffffu);
    sum += 0x0011u + udp_len;
    sum = csum_add(sum, udp, 8u);
    sum = csum_add(sum, out + 42, 8u);
    sum = csum_add(sum, frame, len);
    csum = (uint16_t)~csum_fold(sum);
    if (csum == 0u)
        csum = 0xffffu;
    put_be16(udp + 6, csum);
    return (int)total;
}

int npu_vxlan_decap(uint8_t *frame, uint32_t len,
                    const struct npu_tunnel_vxlan_cfg *cfg, uint32_t *stripped)
{
    uint32_t ihl;
    uint32_t hdr;
    uint32_t inner;
    uint16_t udp_dst;
    uint32_t vni;

    if (!frame || !stripped || len < NPU_VXLAN_HDR_LEN)
        return NPU_TUN_ERR_FORMAT;
    if (get_be16(frame + 12) != 0x0800u)
        return NPU_TUN_ERR_FORMAT;
    if ((frame[14] >> 4) != 4u)
        return NPU_TUN_ERR_FORMAT;
    ihl = (uint32_t)(frame[14] & 0x0fu) * 4u;
    hdr = 14u + ihl + 8u + 8u;
    if (ihl < 20u || len < hdr || frame[23] != 17u)
        return NPU_TUN_ERR_FORMAT;
    /* Reject IPv4 fragments (MF bit or non-zero fragment offset). */
    if ((get_be16(frame + 20) & 0x3fffu) != 0u)
        return NPU_TUN_ERR_FORMAT;
    udp_dst = get_be16(frame + 14u + ihl + 2u);
    if (cfg && cfg->dst_port && udp_dst != cfg->dst_port)
        return NPU_TUN_ERR_FORMAT;
    if ((frame[14u + ihl + 8u] & 0x08u) == 0u)
        return NPU_TUN_ERR_FORMAT;
    vni = ((uint32_t)frame[14u + ihl + 12u] << 16) |
          ((uint32_t)frame[14u + ihl + 13u] << 8) |
          frame[14u + ihl + 14u];
    if (cfg && cfg->vni && vni != (cfg->vni & 0xffffffu))
        return NPU_TUN_ERR_FORMAT;
    inner = len - hdr;
    *stripped = hdr;
    return (int)inner;
}

int npu_srv6_encap(uint8_t *frame, uint32_t room, uint32_t len, uint32_t mtu,
                   const struct npu_tunnel_srv6_cfg *cfg)
{
    uint32_t n;
    uint32_t srh_len;
    uint32_t hdr_len;
    uint32_t total;
    uint32_t i;
    uint8_t *out;
    uint8_t *ip6;
    uint8_t *srh;
    uint8_t *seglist;
    uint8_t inner_next;
    uint16_t inner_eth;

    uint32_t inner_len;
    uint32_t prepend;

    if (!frame || !cfg || len < 14u)
        return NPU_TUN_ERR_EINVAL;
    n = cfg->nsegs;
    if (n == 0u || n > NPU_SRV6_MAX_SEGS)
        return NPU_TUN_ERR_EINVAL;
    inner_eth = get_be16(frame + 12);
    if (inner_eth == 0x86ddu) {
        if (len < 14u + 40u)
            return NPU_TUN_ERR_EINVAL;
        inner_next = 41u;
    } else if (inner_eth == 0x0800u) {
        if (len < 14u + 20u)
            return NPU_TUN_ERR_EINVAL;
        inner_next = 4u;
    } else {
        return NPU_TUN_ERR_FORMAT;
    }
    inner_len = len - 14u;
    hdr_len = NPU_SRV6_TOTAL(n);
    prepend = hdr_len - 14u;
    if (room < prepend)
        return NPU_TUN_ERR_ROOM;
    total = inner_len + hdr_len;
    if (total > mtu)
        return NPU_TUN_ERR_MTU;

    out = frame - prepend;
    put_eth(out, cfg->dst_mac, cfg->src_mac, 0x86ddu);

    ip6 = out + 14;
    bzero(ip6, 40u);
    ip6[0] = 0x60u;
    ip6[1] = (uint8_t)((cfg->flow_label >> 16) & 0x0fu);
    ip6[2] = (uint8_t)((cfg->flow_label >> 8) & 0xffu);
    ip6[3] = (uint8_t)(cfg->flow_label & 0xffu);
    put_be16(ip6 + 4, (uint16_t)(8u + 16u * n + inner_len));
    ip6[6] = 43u; /* routing header */
    ip6[7] = cfg->hop_limit ? cfg->hop_limit : 64u;
    bcopy(ip6 + 8, cfg->src_ip6, 16u);
    bcopy(ip6 + 24, cfg->segs[0], 16u); /* DA = first segment */

    srh = ip6 + 40;
    bzero(srh, 8u + 16u * n);
    srh_len = 8u + 16u * n;
    srh[0] = inner_next;
    srh[1] = (uint8_t)(srh_len / 8u - 1u); /* Hdr Ext Len */
    srh[2] = 4u;                            /* Routing Type = SRH */
    srh[3] = (uint8_t)(n - 1u);             /* Segments Left */
    srh[4] = (uint8_t)(n - 1u);             /* Last Entry */
    srh[5] = 0;
    put_be16(srh + 6, 0);
    seglist = srh + 8;
    for (i = 0; i < n; i++)
        bcopy(seglist + 16u * i, cfg->segs[n - 1u - i], 16u);
    return (int)total;
}

int npu_srv6_decap(uint8_t *frame, uint32_t len, uint32_t *stripped)
{
    uint32_t hdr_ext_len;
    uint32_t srh_len;
    uint32_t total;

    if (!frame || !stripped || len < 14u + 40u + 8u)
        return NPU_TUN_ERR_FORMAT;
    if (get_be16(frame + 12) != 0x86ddu)
        return NPU_TUN_ERR_FORMAT;
    if ((frame[14] >> 4) != 6u || frame[20] != 43u)
        return NPU_TUN_ERR_FORMAT;
    /* SRH Routing Type is byte 2 (frame[56]); Next Header is byte 0 (frame[54]). */
    if (frame[56] != 4u)
        return NPU_TUN_ERR_FORMAT;
    if (frame[54] != 4u && frame[54] != 41u && frame[54] != 143u)
        return NPU_TUN_ERR_FORMAT;
    hdr_ext_len = frame[55];
    srh_len = (hdr_ext_len + 1u) * 8u;
    total = 14u + 40u + srh_len;
    if (srh_len < 8u || total > len)
        return NPU_TUN_ERR_FORMAT;
    *stripped = total;
    return (int)(len - total);
}

int npu_mapt_encap(uint8_t *frame, uint32_t room, uint32_t len, uint32_t mtu,
                   const struct npu_tunnel_mapt_cfg *cfg)
{
    uint32_t total;
    uint8_t *out;
    uint8_t *ip6;
    uint32_t v4src;
    uint32_t v4dst;

    uint32_t inner_len;
    uint32_t prepend;

    if (!frame || !cfg || len < 14u + 20u)
        return NPU_TUN_ERR_EINVAL;
    if (get_be16(frame + 12) != 0x0800u)
        return NPU_TUN_ERR_EINVAL;
    inner_len = len - 14u;
    prepend = NPU_MAPT_HDR_LEN - 14u;
    if (room < prepend)
        return NPU_TUN_ERR_ROOM;
    total = inner_len + NPU_MAPT_HDR_LEN;
    if (total > mtu)
        return NPU_TUN_ERR_MTU;
    v4src = get_be32(frame + 26);
    v4dst = get_be32(frame + 30);

    out = frame - prepend;
    put_eth(out, cfg->dst_mac, cfg->src_mac, 0x86ddu);
    ip6 = out + 14;
    bzero(ip6, 40u);
    ip6[0] = 0x60u;
    put_be16(ip6 + 4, (uint16_t)inner_len); /* payload is the inner IPv4 packet */
    ip6[6] = 4u;                      /* next header = IPv4 */
    ip6[7] = cfg->hop_limit ? cfg->hop_limit : 64u;
    bcopy(ip6 + 8, cfg->src_prefix, 8u);
    put_be32(ip6 + 16, v4src);
    put_be32(ip6 + 20, 0u);
    bcopy(ip6 + 24, cfg->dst_prefix, 8u);
    put_be32(ip6 + 32, v4dst);
    put_be32(ip6 + 36, 0u);
    return (int)total;
}

int npu_mapt_decap(uint8_t *frame, uint32_t len,
                   const struct npu_tunnel_mapt_cfg *cfg, uint32_t *stripped)
{
    const uint8_t *ip6;
    uint32_t i;

    if (!frame || !cfg || !stripped || len < NPU_MAPT_HDR_LEN)
        return NPU_TUN_ERR_FORMAT;
    if (get_be16(frame + 12) != 0x86ddu)
        return NPU_TUN_ERR_FORMAT;
    ip6 = frame + 14;
    if ((ip6[0] >> 4) != 6u || ip6[6] != 4u)
        return NPU_TUN_ERR_FORMAT;
    for (i = 0; i < 8u; i++) {
        if (ip6[8 + i] != cfg->src_prefix[i] ||
            ip6[24 + i] != cfg->dst_prefix[i])
            return NPU_TUN_ERR_FORMAT;
    }
    *stripped = NPU_MAPT_HDR_LEN;
    return (int)(len - NPU_MAPT_HDR_LEN);
}
