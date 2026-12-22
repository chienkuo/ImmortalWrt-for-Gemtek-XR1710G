/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room tunnel header transform algorithms (host-testable, no MMIO).
 * All packet buffers are little-endian network frames starting at the
 * Ethernet header.  Encapsulation writes the new headers into the `room`
 * bytes immediately before the frame and returns the new frame length; the
 * caller's new frame pointer is `frame - header_length`.
 */
#ifndef ALGO_TUNNEL_H
#define ALGO_TUNNEL_H

#include <stdint.h>

#define NPU_TUN_ERR_EINVAL   (-1)
#define NPU_TUN_ERR_ROOM     (-2)
#define NPU_TUN_ERR_MTU      (-3)
#define NPU_TUN_ERR_FORMAT   (-4)

#define NPU_VXLAN_HDR_LEN    50u  /* 14 eth + 20 ipv4 + 8 udp + 8 vxlan */
#define NPU_SRV6_MAX_SEGS    4u
#define NPU_SRV6_ETH_HDR_LEN 14u
#define NPU_SRV6_IP6_LEN     40u
#define NPU_SRV6_SRH_LEN(n)  (8u + 16u * (n))
#define NPU_SRV6_TOTAL(n)    (NPU_SRV6_ETH_HDR_LEN + NPU_SRV6_IP6_LEN + NPU_SRV6_SRH_LEN(n))
#define NPU_MAPT_HDR_LEN     54u  /* 14 eth + 40 ipv6 */
#define NPU_TUN_MTU_DEFAULT  1500u

struct npu_tunnel_vxlan_cfg {
    uint8_t  dst_mac[6];
    uint8_t  src_mac[6];
    uint32_t src_ip;      /* network byte order */
    uint32_t dst_ip;
    uint16_t src_port;    /* host byte order */
    uint16_t dst_port;    /* 4789 */
    uint32_t vni;         /* low 24 bits */
    uint8_t  ttl;
};

struct npu_tunnel_srv6_cfg {
    uint8_t  src_mac[6];
    uint8_t  dst_mac[6];
    uint8_t  src_ip6[16];
    uint8_t  dst_ip6[16];
    uint8_t  segs[NPU_SRV6_MAX_SEGS][16]; /* path order: segs[0] is first */
    uint8_t  nsegs;       /* 1..4 */
    uint8_t  ttl;         /* Ethernet? kept for symmetry with VXLAN */
    uint8_t  hop_limit;
    uint32_t flow_label;  /* low 20 bits */
    uint32_t vrf;         /* opaque template id */
};

struct npu_tunnel_mapt_cfg {
    uint8_t  src_mac[6];
    uint8_t  dst_mac[6];
    uint8_t  src_prefix[8]; /* 64-bit rule prefix, bytes 0..7 */
    uint8_t  dst_prefix[8];
    uint8_t  ttl;
    uint8_t  hop_limit;
};

uint16_t npu_ip_checksum(const void *data, uint32_t len);
int npu_vxlan_encap(uint8_t *frame, uint32_t room, uint32_t len, uint32_t mtu,
                    const struct npu_tunnel_vxlan_cfg *cfg);
int npu_vxlan_decap(uint8_t *frame, uint32_t len,
                    const struct npu_tunnel_vxlan_cfg *cfg, uint32_t *stripped);
int npu_srv6_encap(uint8_t *frame, uint32_t room, uint32_t len, uint32_t mtu,
                   const struct npu_tunnel_srv6_cfg *cfg);
int npu_srv6_decap(uint8_t *frame, uint32_t len, uint32_t *stripped);
int npu_mapt_encap(uint8_t *frame, uint32_t room, uint32_t len, uint32_t mtu,
                   const struct npu_tunnel_mapt_cfg *cfg);
int npu_mapt_decap(uint8_t *frame, uint32_t len,
                   const struct npu_tunnel_mapt_cfg *cfg, uint32_t *stripped);

#endif /* ALGO_TUNNEL_H */
