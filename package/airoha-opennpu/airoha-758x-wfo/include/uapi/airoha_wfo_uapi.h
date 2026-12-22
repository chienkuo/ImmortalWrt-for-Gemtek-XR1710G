/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * User-space ABI for /dev/airoha-wfo (kmod-airoha-wfo).
 * The structures mirror airoha-npu-wfo/include/wfo_protocol.h; all fields
 * are 32-bit little-endian values.
 */
#ifndef _UAPI_AIROHA_WFO_H
#define _UAPI_AIROHA_WFO_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define AIROHA_WFO_IOC_MAGIC       'W'
#define AIROHA_WFO_MAX_SITES       32U
#define AIROHA_WFO_SITE_SIZE       96U

struct airoha_wfo_site_uapi {
    __u32 valid;
    __u32 flags;
    __u32 limit_frames;
    __u32 target_frames;
    __u32 interval_us;
    __u32 delay_us;
    __u32 min_q;
    __u32 small_len;
    __u32 first_above_us;
    __u32 drop_next_us;
    __u32 count;
    __u32 dropping;
    __u32 above;
    __u32 oldest_us;
    __u32 sent;
    __u32 done;
    __u32 limit_drops;
    __u32 aqm_drops;
    __u32 last_drop_us;
    __u32 reserved[5];
};

struct airoha_wfo_site_req {
    __u32 site_id;
    struct airoha_wfo_site_uapi site;
};

struct airoha_wfo_ring_req {
    __u32 ring_id;
    __u32 action;
};

struct airoha_wfo_info {
    __u32 abi_version;
    __u32 wifi_profile;
    __u32 max_sites;
    __u32 tx_ring_size;
    __u32 rx_ring_size;
    __u32 supported_caps;
    __u32 unsupported_caps;
    __u32 firmware_ready;
    __u32 tx_enabled;
    __u32 rx_enabled;
    __u32 tx_head;
    __u32 tx_tail;
    __u32 rx_head;
    __u32 rx_tail;
    __u32 tx_accepted;
    __u32 tx_drop_limit;
    __u32 tx_drop_aqm;
    __u32 tx_invalid;
    __u32 rx_processed;
    __u32 rx_invalid;
    __u32 ap_vlan_rejects;
    __u32 reserved[7];
};

struct airoha_wfo_stats_req {
    __u32 value;
    __u32 reserved[3];
};

#define AIROHA_WFO_IOC_GET_INFO    _IOR(AIROHA_WFO_IOC_MAGIC, 0, struct airoha_wfo_info)
#define AIROHA_WFO_IOC_SITE_SET    _IOWR(AIROHA_WFO_IOC_MAGIC, 1, struct airoha_wfo_site_req)
#define AIROHA_WFO_IOC_SITE_GET    _IOWR(AIROHA_WFO_IOC_MAGIC, 2, struct airoha_wfo_site_req)
#define AIROHA_WFO_IOC_SITE_RESET  _IOW(AIROHA_WFO_IOC_MAGIC, 3, __u32)
#define AIROHA_WFO_IOC_RING_CFG    _IOW(AIROHA_WFO_IOC_MAGIC, 4, struct airoha_wfo_ring_req)
#define AIROHA_WFO_IOC_GET_STATS   _IOR(AIROHA_WFO_IOC_MAGIC, 5, struct airoha_wfo_info)

#endif /* _UAPI_AIROHA_WFO_H */
