/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Narrow mt76-facing hook of kmod-airoha-wfo.
 *
 * mt76 itself is not patched.  An optional out-of-tree glue (documented in
 * docs/mt76-hook.md) calls these exported GPL symbols from the station
 * add/remove and tx-done drain paths.  The NPU firmware performs the actual
 * per-station queue limit and CoDel drops; this module only maintains the
 * host-shared site table and ring descriptors.
 */
#ifndef AIROHA_WFO_MT76_H
#define AIROHA_WFO_MT76_H

#include <linux/types.h>
#include <linux/dma-mapping.h>

struct airoha_wfo_mt76_sta_info {
    __u32 flags;          /* WFO_TX_F_* / WFO_RX_F_* values from wfo_protocol.h */
    __u32 limit_frames;   /* 0 = use module default */
    __u32 target_frames;
    __u32 interval_us;
    __u32 delay_us;
    __u32 min_q;
    __u32 small_len;
    __u32 iftype;         /* NL80211_IFTYPE_*; AP_VLAN returns -EOPNOTSUPP */
};

/* Reject interface types that must remain on the Linux software bridge
 * (specifically NL80211_IFTYPE_AP_VLAN for WDS/Mesh child links). */
int airoha_wfo_mt76_check_iftype(u32 iftype);

/* Allocate a site table entry for a station wcid (0..1023).  Returns the
 * site index (0..31) or a negative errno (-ENODEV firmware not ready,
 * -ENOSPC no free site, -EINVAL bad wcid). */
int airoha_wfo_mt76_station_add(u16 wcid,
                                const struct airoha_wfo_mt76_sta_info *info);

/* Release the site entry of a station.  Returns 0 or -ENOENT. */
int airoha_wfo_mt76_station_del(u16 wcid);

/* Report tx-done completions for a station (adds to the firmware-read
 * done counter).  Returns 0 or -ENOENT. */
int airoha_wfo_mt76_tx_done(u16 wcid, u32 frames);

/* Submit a host-shared TX descriptor for a station.  data is the NPU
 * physical address of the frame; ownership of the buffer remains with the
 * caller until the corresponding tx_done completion.  Returns 0, -ENOSPC
 * (ring full), -ENODEV (ring disabled/firmware not ready) or -EINVAL. */
int airoha_wfo_mt76_tx_submit(u16 wcid, u32 cookie, dma_addr_t data,
                              u32 len, u32 flags);

/* Submit a host-shared RX descriptor (WED/RRO-derived generic descriptor)
 * for a station.  Returns 0 or a negative errno. */
int airoha_wfo_mt76_rx_submit(u16 wcid, u32 cookie, dma_addr_t data,
                              u32 len, u32 flags);

#endif /* AIROHA_WFO_MT76_H */
