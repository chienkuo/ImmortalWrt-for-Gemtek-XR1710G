/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * IPTV multicast-to-unicast frame rewrite: destination MAC, optional
 * existing 802.1Q VID and optional IPv4 destination with checksum fix.
 */
#include "algo_m2u.h"
#include "algo_tunnel.h"

int npu_m2u_sub_matches(const struct npu_m2u_sub *sub, uint32_t group_id)
{
    return sub && sub->valid && sub->group_id == group_id;
}

int npu_m2u_rewrite_frame(uint8_t *frame, uint32_t len,
                          const struct npu_m2u_sub *sub)
{
    uint32_t off = 12u;
    uint16_t ethertype;
    uint32_t l3;

    if (!frame || !sub || len < 14u)
        return NPU_M2U_ERR_EINVAL;
    frame[0] = sub->dst_mac[0];
    frame[1] = sub->dst_mac[1];
    frame[2] = sub->dst_mac[2];
    frame[3] = sub->dst_mac[3];
    frame[4] = sub->dst_mac[4];
    frame[5] = sub->dst_mac[5];
    ethertype = (uint16_t)(((uint16_t)frame[12] << 8) | frame[13]);
    if ((ethertype == 0x8100u || ethertype == 0x88a8u) && len >= 18u) {
        if (sub->vlan_mode == 1u) {
            uint16_t tci = (uint16_t)(((uint16_t)frame[14] << 8) | frame[15]);

            tci = (uint16_t)((tci & 0xf000u) | (sub->vlan_id & 0x0fffu));
            frame[14] = (uint8_t)(tci >> 8);
            frame[15] = (uint8_t)tci;
        }
        ethertype = (uint16_t)(((uint16_t)frame[16] << 8) | frame[17]);
        off = 16u;
    }
    l3 = off + 2u;
    if ((sub->flags & NPU_M2U_F_REWRITE_IP) && ethertype == 0x0800u &&
        len >= l3 + 20u && (frame[l3] >> 4) == 4u) {
        uint32_t ihl = (uint32_t)(frame[l3] & 0x0fu) * 4u;

        if (ihl >= 20u && len >= l3 + ihl) {
            uint32_t old_dst = ((uint32_t)frame[l3 + 16] << 24) |
                               ((uint32_t)frame[l3 + 17] << 16) |
                               ((uint32_t)frame[l3 + 18] << 8) |
                               frame[l3 + 19];

            frame[l3 + 16] = (uint8_t)(sub->ipv4_dst >> 24);
            frame[l3 + 17] = (uint8_t)(sub->ipv4_dst >> 16);
            frame[l3 + 18] = (uint8_t)(sub->ipv4_dst >> 8);
            frame[l3 + 19] = (uint8_t)sub->ipv4_dst;
            frame[l3 + 10] = 0;
            frame[l3 + 11] = 0;
            {
                uint16_t csum = npu_ip_checksum(frame + l3, ihl);

                frame[l3 + 10] = (uint8_t)(csum >> 8);
                frame[l3 + 11] = (uint8_t)csum;
            }
            /* RFC 1624 incremental UDP checksum update when checksum != 0. */
            if (frame[l3 + 9] == 17u && len >= l3 + ihl + 8u) {
                uint32_t u = l3 + ihl;
                uint16_t uc = (uint16_t)(((uint16_t)frame[u + 6] << 8) |
                                         frame[u + 7]);
                if (uc != 0u) {
                    uint32_t acc = (uint16_t)~uc;
                    uint16_t o0 = (uint16_t)(old_dst >> 16);
                    uint16_t o1 = (uint16_t)old_dst;
                    uint16_t n0 = (uint16_t)(sub->ipv4_dst >> 16);
                    uint16_t n1 = (uint16_t)sub->ipv4_dst;

                    acc += (uint16_t)~o0;
                    acc += (uint16_t)~o1;
                    acc += n0;
                    acc += n1;
                    while (acc >> 16)
                        acc = (acc & 0xffffu) + (acc >> 16);
                    uc = (uint16_t)~acc;
                    if (uc == 0u)
                        uc = 0xffffu;
                    frame[u + 6] = (uint8_t)(uc >> 8);
                    frame[u + 7] = (uint8_t)uc;
                }
            }
        }
    }
    return NPU_M2U_OK;
}
