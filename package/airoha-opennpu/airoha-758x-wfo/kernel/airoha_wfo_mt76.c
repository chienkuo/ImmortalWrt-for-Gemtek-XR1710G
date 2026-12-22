// SPDX-License-Identifier: GPL-2.0-only
/*
 * mt76-facing hook implementation for kmod-airoha-wfo.
 * See include/airoha_wfo_mt76.h and docs/mt76-hook.md.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/io.h>
#include <linux/stddef.h>
#include <linux/dma-mapping.h>
#include <uapi/linux/nl80211.h>

#include "airoha_wfo_internal.h"
#include "airoha_wfo_mt76.h"

extern unsigned int wfo_limit_frames;
extern unsigned int wfo_target_frames;
extern unsigned int wfo_interval_us;
extern unsigned int wfo_delay_us;
extern unsigned int wfo_min_q;
extern unsigned int wfo_small_len;

static int wfo_lookup_wcid(struct airoha_wfo_dev *w, u16 wcid)
{
    if (wcid >= AIROHA_WFO_WCID_MAX)
        return -1;
    return w->sta_map[wcid];
}

static void wfo_fill_default_site(struct npu_wfo_site *site,
                                  const struct airoha_wfo_mt76_sta_info *info)
{
    u32 limit = wfo_limit_frames;
    u32 target = wfo_target_frames;
    u32 interval = wfo_interval_us;
    u32 delay = wfo_delay_us;
    u32 min_q = wfo_min_q;
    u32 small = wfo_small_len;
    u32 flags = WFO_SITE_F_VALID;

    if (info) {
        if (info->limit_frames)
            limit = info->limit_frames;
        if (info->target_frames)
            target = info->target_frames;
        if (info->interval_us)
            interval = info->interval_us;
        if (info->delay_us)
            delay = info->delay_us;
        if (info->min_q)
            min_q = info->min_q;
        if (info->small_len)
            small = info->small_len;
    }
    memset(site, 0, sizeof(*site));
    site->valid = 1;
    if (limit)
        flags |= WFO_SITE_F_LIMIT_EN;
    if (target)
        flags |= WFO_SITE_F_TARGET_EN;
    if (delay)
        flags |= WFO_SITE_F_DELAY_EN;
    site->flags = flags;
    site->limit_frames = limit;
    site->target_frames = target;
    site->interval_us = interval;
    site->delay_us = delay;
    site->min_q = min_q;
    site->small_len = small;
}

int airoha_wfo_mt76_check_iftype(u32 iftype)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;
    unsigned long flags;

    BUILD_BUG_ON(WFO_IFTYPE_AP_VLAN != NL80211_IFTYPE_AP_VLAN);
    if (iftype == NL80211_IFTYPE_AP_VLAN) {
        if (w) {
            spin_lock_irqsave(&w->lock, flags);
            w->ap_vlan_rejects++;
            spin_unlock_irqrestore(&w->lock, flags);
        }
        return -EOPNOTSUPP;
    }
    return 0;
}
EXPORT_SYMBOL_GPL(airoha_wfo_mt76_check_iftype);

int airoha_wfo_mt76_station_add(u16 wcid,
                                const struct airoha_wfo_mt76_sta_info *info)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;
    struct npu_wfo_site site;
    unsigned long flags;
    int idx = -1;
    unsigned int i;

    if (!w || !airoha_wfo_ready(w))
        return -ENODEV;
    if (wcid >= AIROHA_WFO_WCID_MAX)
        return -EINVAL;
    /* WDS / Mesh AP_VLAN child interfaces stay on the Linux software bridge
     * to prevent ARP/TX stalls. */
    if (info && (info->iftype == NL80211_IFTYPE_AP_VLAN ||
                 (info->flags & WFO_STA_F_AP_VLAN))) {
        spin_lock_irqsave(&w->lock, flags);
        w->ap_vlan_rejects++;
        spin_unlock_irqrestore(&w->lock, flags);
        return -EOPNOTSUPP;
    }
    wfo_fill_default_site(&site, info);
    spin_lock_irqsave(&w->lock, flags);
    if (w->sta_map[wcid] >= 0) {
        idx = w->sta_map[wcid];
        wfo_store_site(w, (unsigned int)idx, &site);
        spin_unlock_irqrestore(&w->lock, flags);
        return idx;
    }
    for (i = 0; i < WFO_MAX_SITES; i++) {
        int used = 0;
        u16 k;
        u8 __iomem *p = (u8 __iomem *)w->base + WFO_SHMEM_SITES_OFF +
                        i * sizeof(struct npu_wfo_site);

        for (k = 0; k < AIROHA_WFO_WCID_MAX; k++) {
            if (w->sta_map[k] == (s16)i) {
                used = 1;
                break;
            }
        }
        if (used)
            continue;
        if (readl(p) != 0) /* configured by ioctl, not owned by the hook */
            continue;
        idx = (int)i;
        break;
    }
    if (idx < 0) {
        spin_unlock_irqrestore(&w->lock, flags);
        return -ENOSPC;
    }
    wfo_store_site(w, (unsigned int)idx, &site);
    w->sta_map[wcid] = (s16)idx;
    spin_unlock_irqrestore(&w->lock, flags);
    return idx;
}
EXPORT_SYMBOL_GPL(airoha_wfo_mt76_station_add);

int airoha_wfo_mt76_station_del(u16 wcid)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;
    struct npu_wfo_site zero;
    unsigned long flags;
    int idx;

    if (!w || !airoha_wfo_ready(w))
        return -ENODEV;
    if (wcid >= AIROHA_WFO_WCID_MAX)
        return -EINVAL;
    spin_lock_irqsave(&w->lock, flags);
    idx = wfo_lookup_wcid(w, wcid);
    if (idx < 0) {
        spin_unlock_irqrestore(&w->lock, flags);
        return -ENOENT;
    }
    memset(&zero, 0, sizeof(zero));
    wfo_store_site(w, (unsigned int)idx, &zero);
    w->sta_map[wcid] = -1;
    spin_unlock_irqrestore(&w->lock, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(airoha_wfo_mt76_station_del);

int airoha_wfo_mt76_tx_done(u16 wcid, u32 frames)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;
    unsigned long flags;
    int idx;
    u8 __iomem *p;

    if (!w || !airoha_wfo_ready(w))
        return -ENODEV;
    if (wcid >= AIROHA_WFO_WCID_MAX)
        return -EINVAL;
    spin_lock_irqsave(&w->lock, flags);
    idx = wfo_lookup_wcid(w, wcid);
    if (idx < 0) {
        spin_unlock_irqrestore(&w->lock, flags);
        return -ENOENT;
    }
    p = (u8 __iomem *)w->base + WFO_SHMEM_SITES_OFF +
        (unsigned int)idx * sizeof(struct npu_wfo_site);
    {
        u32 done = readl(p + offsetof(struct npu_wfo_site, done));
        u32 next = done + frames;

        if (next < done)
            next = 0xffffffffu;
        writel(next, p + offsetof(struct npu_wfo_site, done));
        wmb();
    }
    spin_unlock_irqrestore(&w->lock, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(airoha_wfo_mt76_tx_done);

static int wfo_submit_desc(unsigned int ring_off, unsigned int ring_size,
                           unsigned int ctrl_en_off,
                           unsigned int ctrl_head_off, unsigned int ctrl_tail_off,
                           u16 wcid, u32 cookie, dma_addr_t data, u32 len,
                           u32 flags, u32 *seq)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;
    unsigned long irqflags;
    u8 __iomem *ctrl;
    u8 __iomem *desc;
    u32 head, tail;
    int idx;

    if (!w || !airoha_wfo_ready(w))
        return -ENODEV;
    if (!len || len > 4096u || !data)
        return -EINVAL;
    if (upper_32_bits((u64)data))
        return -EINVAL;
    spin_lock_irqsave(&w->lock, irqflags);
    idx = wfo_lookup_wcid(w, wcid);
    if (idx < 0) {
        spin_unlock_irqrestore(&w->lock, irqflags);
        return -ENOENT;
    }
    ctrl = (u8 __iomem *)w->base + WFO_SHMEM_CTRL_OFF;
    if (!readl(ctrl + ctrl_en_off)) {
        spin_unlock_irqrestore(&w->lock, irqflags);
        return -ENODEV;
    }
    head = readl(ctrl + ctrl_head_off);
    tail = readl(ctrl + ctrl_tail_off);
    if ((tail - head) >= ring_size) {
        spin_unlock_irqrestore(&w->lock, irqflags);
        return -ENOSPC;
    }
    desc = (u8 __iomem *)w->base + ring_off +
           (tail & (ring_size - 1u)) * 32u;
    writel(cookie, desc + 0);
    writel((u32)data, desc + 4);
    writel(len, desc + 8);
    writel((u32)idx, desc + 12);
    writel(flags | WFO_TX_F_VALID, desc + 16);
    writel(++(*seq), desc + 20);
    writel(WFO_DESC_PENDING, desc + 24);
    writel(0, desc + 28);
    wmb();
    writel(tail + 1u, ctrl + ctrl_tail_off);
    wmb();
    spin_unlock_irqrestore(&w->lock, irqflags);
    return 0;
}

int airoha_wfo_mt76_tx_submit(u16 wcid, u32 cookie, dma_addr_t data, u32 len,
                              u32 flags)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;

    if (!w)
        return -ENODEV;
    return wfo_submit_desc(WFO_SHMEM_TX_RING_OFF, WFO_TX_RING_SIZE,
                           offsetof(struct npu_wfo_ctrl, tx_enabled),
                           offsetof(struct npu_wfo_ctrl, tx_head),
                           offsetof(struct npu_wfo_ctrl, tx_tail),
                           wcid, cookie, data, len, flags, &w->tx_seq);
}
EXPORT_SYMBOL_GPL(airoha_wfo_mt76_tx_submit);

int airoha_wfo_mt76_rx_submit(u16 wcid, u32 cookie, dma_addr_t data, u32 len,
                              u32 flags)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;

    if (!w)
        return -ENODEV;
    return wfo_submit_desc(WFO_SHMEM_RX_RING_OFF, WFO_RX_RING_SIZE,
                           offsetof(struct npu_wfo_ctrl, rx_enabled),
                           offsetof(struct npu_wfo_ctrl, rx_head),
                           offsetof(struct npu_wfo_ctrl, rx_tail),
                           wcid, cookie, data, len, flags, &w->rx_seq);
}
EXPORT_SYMBOL_GPL(airoha_wfo_mt76_rx_submit);
