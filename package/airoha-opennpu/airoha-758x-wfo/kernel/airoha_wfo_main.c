// SPDX-License-Identifier: GPL-2.0-only
/*
 * kmod-airoha-wfo: host side of the OpenNPU WiFi offload site/ring protocol.
 *
 * Maps the NPU shared SRAM window, exposes the per-station site table and
 * the generic TX/RX descriptor ring configuration through /dev/airoha-wfo,
 * and provides the mt76-facing hook symbols (see airoha_wfo_mt76.c).
 * Silicon-specific Eagle/Kite ring programming is deliberately not offered:
 * RING_CFG returns -ENOTSUP for every silicon ring id.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/io.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/stddef.h>
#include <uapi/linux/nl80211.h>

#include "airoha_wfo_internal.h"
#include "airoha_wfo_mt76.h"
#include "airoha_wfo_uapi.h"
#if __has_include(<linux/airoha_soc_bus.h>)
#include <linux/airoha_soc_bus.h>
#endif

/* Defaults applied to a new station site (module parameters). */
unsigned int wfo_limit_frames = 8192;
module_param_named(limit_frames, wfo_limit_frames, uint, 0644);
MODULE_PARM_DESC(limit_frames, "per-station hard queue limit in frames (0 = off)");

unsigned int wfo_target_frames;
module_param_named(target_frames, wfo_target_frames, uint, 0644);
MODULE_PARM_DESC(target_frames, "per-station frame standing-queue target (0 = off)");

unsigned int wfo_interval_us = 100000;
module_param_named(interval_us, wfo_interval_us, uint, 0644);
MODULE_PARM_DESC(interval_us, "CoDel interval in microseconds");

unsigned int wfo_delay_us = 10000;
module_param_named(delay_us, wfo_delay_us, uint, 0644);
MODULE_PARM_DESC(delay_us, "CoDel delay target in microseconds (0 = off)");

unsigned int wfo_min_q = 64;
module_param_named(min_q, wfo_min_q, uint, 0644);
MODULE_PARM_DESC(min_q, "minimum frames in the chip before the delay target applies");

unsigned int wfo_small_len = 256;
module_param_named(small_len, wfo_small_len, uint, 0644);
MODULE_PARM_DESC(small_len, "frames this length or shorter skip AQM drops (0 = none)");

struct airoha_wfo_dev *airoha_wfo_g;

static inline u32 wfo_rd32(struct airoha_wfo_dev *w, u32 off)
{
    return readl(w->base + off);
}

static inline void wfo_wr32(struct airoha_wfo_dev *w, u32 off, u32 val)
{
    writel(val, w->base + off);
}

int airoha_wfo_ready(struct airoha_wfo_dev *w)
{
    u32 magic, ver;

    if (!w || !w->base)
        return 0;
    magic = wfo_rd32(w, WFO_SHMEM_CTRL_OFF);
    ver = wfo_rd32(w, WFO_SHMEM_CTRL_OFF + 4);

    if (magic == WFO_CTRL_MAGIC)
        return ver == WFO_PROTO_VERSION;
    /* WFO3: the MT7996 backend publishes its telemetry snapshot at the same
     * shared-SRAM offset, so the old npu_wfo_ctrl is gone. */
    if (magic == WFO_MT7996_TELEM_MAGIC)
        return ver != 0;
    return 0;
}

static bool wfo_is_telem(struct airoha_wfo_dev *w)
{
    return w &&
           wfo_rd32(w, WFO_SHMEM_CTRL_OFF) == WFO_MT7996_TELEM_MAGIC;
}

void wfo_read_site(struct airoha_wfo_dev *w, unsigned int idx,
                   struct npu_wfo_site *out)
{
    u8 __iomem *p = (u8 __iomem *)w->base + WFO_SHMEM_SITES_OFF +
                    idx * sizeof(struct npu_wfo_site);
    u32 *dst = (u32 *)out;
    unsigned int i;

    BUILD_BUG_ON(sizeof(struct npu_wfo_site) % 4 != 0);
    for (i = 0; i < sizeof(struct npu_wfo_site) / 4; i++)
        dst[i] = readl(p + i * 4);
}

void wfo_store_site(struct airoha_wfo_dev *w, unsigned int idx,
                    const struct npu_wfo_site *in)
{
    u8 __iomem *p = (u8 __iomem *)w->base + WFO_SHMEM_SITES_OFF +
                    idx * sizeof(struct npu_wfo_site);
    const u32 *src = (const u32 *)in;
    unsigned int i;

    /* Invalidate first so the firmware never observes a half-updated site. */
    writel(0, p);
    wmb();
    for (i = 1; i < sizeof(struct npu_wfo_site) / 4; i++)
        writel(src[i], p + i * 4);
    wmb();
    writel(src[0], p);
    wmb();
}

static void wfo_copy_dev_to_user(struct npu_wfo_site *dst,
                                 const struct npu_wfo_site *src)
{
    memcpy(dst, src, sizeof(*dst));
}

static void wfo_fill_info(struct airoha_wfo_dev *w, struct airoha_wfo_info *info)
{
    u32 c = WFO_SHMEM_CTRL_OFF;
    int ready = airoha_wfo_ready(w);

    memset(info, 0, sizeof(*info));
    info->abi_version = WFO_PROTO_VERSION;
    info->max_sites = WFO_MAX_SITES;
    info->tx_ring_size = WFO_TX_RING_SIZE;
    info->rx_ring_size = WFO_RX_RING_SIZE;
    info->firmware_ready = ready;
    if (!ready)
        return;
    if (wfo_is_telem(w)) {
        u32 sf = wfo_rd32(w, c + offsetof(struct npu_wfo_mt7996_telem, state_flags));

        info->wifi_profile = wfo_rd32(w, c + offsetof(struct npu_wfo_mt7996_telem, wifi_profile));
        info->tx_enabled = !!(sf & WFO_MT7996_STATE_TX_ACTIVE);
        info->rx_enabled = !!(sf & WFO_MT7996_STATE_RRO_ACTIVE);
        info->tx_accepted =
            wfo_rd32(w, c + offsetof(struct npu_wfo_mt7996_telem, tx_fast_pkts)) +
            wfo_rd32(w, c + offsetof(struct npu_wfo_mt7996_telem, tx_slow_pkts));
        info->rx_processed =
            wfo_rd32(w, c + offsetof(struct npu_wfo_mt7996_telem, rro_msdus_fast)) +
            wfo_rd32(w, c + offsetof(struct npu_wfo_mt7996_telem, rro_msdus_slow));
        info->tx_invalid = wfo_rd32(w, c + offsetof(struct npu_wfo_mt7996_telem, pool_tx_fail));
        info->rx_invalid = wfo_rd32(w, c + offsetof(struct npu_wfo_mt7996_telem, pool_rx_fail));
        info->supported_caps = WFO_CAP_GENERIC_TX | WFO_CAP_GENERIC_RX |
                               WFO_CAP_SITE_QLIMIT | WFO_CAP_SITE_CODEL;
        info->unsupported_caps = WFO_CAP_SILICON_RRO;
        return;
    }
    info->wifi_profile = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, wifi_profile));
    info->supported_caps =
        wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, supported_rings));
    info->unsupported_caps =
        wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, unsupported_rings));
    info->tx_enabled = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, tx_enabled));
    info->rx_enabled = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, rx_enabled));
    info->tx_head = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, tx_head));
    info->tx_tail = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, tx_tail));
    info->rx_head = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, rx_head));
    info->rx_tail = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, rx_tail));
    info->tx_accepted = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, tx_accepted));
    info->tx_drop_limit = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, tx_drop_limit));
    info->tx_drop_aqm = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, tx_drop_aqm));
    info->tx_invalid = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, tx_invalid));
    info->rx_processed = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, rx_processed));
    info->rx_invalid = wfo_rd32(w, c + offsetof(struct npu_wfo_ctrl, rx_invalid));
    info->ap_vlan_rejects = w->ap_vlan_rejects;
}

static long airoha_wfo_ioctl(struct file *file, unsigned int cmd,
                             unsigned long arg)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;
    int ret = 0;

    (void)file;
    if (!w)
        return -ENODEV;
    /* The WFO3 MT7996 firmware has no WFO1 site table / generic ring control
     * block: only the telemetry snapshot exists at that shared-SRAM offset. */
    if (wfo_is_telem(w) && cmd != AIROHA_WFO_IOC_GET_INFO &&
        cmd != AIROHA_WFO_IOC_GET_STATS)
        return -EOPNOTSUPP;
    switch (cmd) {
    case AIROHA_WFO_IOC_GET_INFO:
    case AIROHA_WFO_IOC_GET_STATS: {
        struct airoha_wfo_info info;
        unsigned long flags;

        if (!airoha_wfo_ready(w))
            return -ENODEV;
        spin_lock_irqsave(&w->lock, flags);
        wfo_fill_info(w, &info);
        spin_unlock_irqrestore(&w->lock, flags);
        return copy_to_user((void __user *)arg, &info, sizeof(info)) ?
               -EFAULT : 0;
    }
    case AIROHA_WFO_IOC_SITE_SET: {
        struct airoha_wfo_site_req req;
        struct npu_wfo_site site;
        unsigned long flags;

        if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
            return -EFAULT;
        if (req.site_id >= WFO_MAX_SITES)
            return -EINVAL;
        if (!airoha_wfo_ready(w))
            return -ENODEV;
        if (req.site.flags & WFO_STA_F_AP_VLAN) {
            spin_lock_irqsave(&w->lock, flags);
            w->ap_vlan_rejects++;
            spin_unlock_irqrestore(&w->lock, flags);
            return -EOPNOTSUPP;
        }
        memset(&site, 0, sizeof(site));
        site.valid = req.site.valid ? 1u : 0u;
        site.flags = req.site.flags & (WFO_SITE_F_VALID | WFO_SITE_F_LIMIT_EN |
                                       WFO_SITE_F_TARGET_EN | WFO_SITE_F_DELAY_EN);
        if (site.valid)
            site.flags |= WFO_SITE_F_VALID;
        else
            site.flags &= ~WFO_SITE_F_VALID;
        site.limit_frames = req.site.limit_frames;
        site.target_frames = req.site.target_frames;
        site.interval_us = req.site.interval_us;
        site.delay_us = req.site.delay_us;
        site.min_q = req.site.min_q;
        site.small_len = req.site.small_len;
        spin_lock_irqsave(&w->lock, flags);
        wfo_store_site(w, req.site_id, &site);
        spin_unlock_irqrestore(&w->lock, flags);
        return 0;
    }
    case AIROHA_WFO_IOC_SITE_GET: {
        struct airoha_wfo_site_req req;
        struct npu_wfo_site site;
        unsigned long flags;

        if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
            return -EFAULT;
        if (req.site_id >= WFO_MAX_SITES)
            return -EINVAL;
        if (!airoha_wfo_ready(w))
            return -ENODEV;
        spin_lock_irqsave(&w->lock, flags);
        wfo_read_site(w, req.site_id, &site);
        spin_unlock_irqrestore(&w->lock, flags);
        wfo_copy_dev_to_user((struct npu_wfo_site *)&req.site, &site);
        return copy_to_user((void __user *)arg, &req, sizeof(req)) ?
               -EFAULT : 0;
    }
    case AIROHA_WFO_IOC_SITE_RESET: {
        u32 site_id;
        struct npu_wfo_site site;
        unsigned long flags;

        if (get_user(site_id, (u32 __user *)arg))
            return -EFAULT;
        if (site_id >= WFO_MAX_SITES)
            return -EINVAL;
        if (!airoha_wfo_ready(w))
            return -ENODEV;
        spin_lock_irqsave(&w->lock, flags);
        wfo_read_site(w, site_id, &site);
        site.first_above_us = 0;
        site.drop_next_us = 0;
        site.count = 0;
        site.dropping = 0;
        site.above = 0;
        site.oldest_us = 0;
        site.sent = 0;
        site.done = 0;
        site.limit_drops = 0;
        site.aqm_drops = 0;
        site.last_drop_us = 0;
        wfo_store_site(w, site_id, &site);
        spin_unlock_irqrestore(&w->lock, flags);
        return 0;
    }
    case AIROHA_WFO_IOC_RING_CFG: {
        struct airoha_wfo_ring_req req;
        unsigned long flags;

        if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
            return -EFAULT;
        if (!airoha_wfo_ready(w))
            return -ENODEV;
        if (req.action != WFO_RING_ACTION_DISABLE &&
            req.action != WFO_RING_ACTION_ENABLE)
            return -EINVAL;
        if (req.ring_id != WFO_RING_GENERIC_TX &&
            req.ring_id != WFO_RING_GENERIC_RX)
            return -EOPNOTSUPP; /* silicon ring programming is not verified */
        spin_lock_irqsave(&w->lock, flags);
        if (req.ring_id == WFO_RING_GENERIC_TX)
            wfo_wr32(w, WFO_SHMEM_CTRL_OFF +
                        offsetof(struct npu_wfo_ctrl, tx_enabled),
                     req.action == WFO_RING_ACTION_ENABLE ? 1u : 0u);
        else
            wfo_wr32(w, WFO_SHMEM_CTRL_OFF +
                        offsetof(struct npu_wfo_ctrl, rx_enabled),
                     req.action == WFO_RING_ACTION_ENABLE ? 1u : 0u);
        wmb();
        spin_unlock_irqrestore(&w->lock, flags);
        return 0;
    }
    default:
        ret = -ENOTTY;
        break;
    }
    return ret;
}

static const struct file_operations airoha_wfo_fops = {
    .owner = THIS_MODULE,
    .unlocked_ioctl = airoha_wfo_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl = airoha_wfo_ioctl,
#endif
};

static struct miscdevice airoha_wfo_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "airoha-wfo",
    .fops = &airoha_wfo_fops,
};

#ifdef AIROHA_SOC_BUS_HAS_WFO_STUB
static int airoha_wfo_dp_sta_add(u16 wcid, u32 flags, u32 limit_frames)
{
    struct airoha_wfo_mt76_sta_info info = {
        .flags = flags,
        .limit_frames = limit_frames,
    };

    return airoha_wfo_mt76_station_add(wcid, &info);
}

static u32 airoha_wfo_dp_get_caps(void)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;

    if (!w || !airoha_wfo_ready(w))
        return 0;
    return wfo_rd32(w, WFO_SHMEM_CTRL_OFF +
                       offsetof(struct npu_wfo_ctrl, supported_rings));
}

static struct airoha_wfo_dp_ops airoha_wfo_dp_ops_g = {
    .abi_version = AIROHA_WFO_DP_ABI_VERSION,
    .backend_family = AIROHA_WFO_BACKEND_GENERIC,
    .caps = WFO_CAP_GENERIC_TX | WFO_CAP_GENERIC_RX |
            WFO_CAP_SITE_QLIMIT | WFO_CAP_SITE_CODEL,
    .sta_add = airoha_wfo_dp_sta_add,
    .sta_del = airoha_wfo_mt76_station_del,
    .tx_done = airoha_wfo_mt76_tx_done,
    .tx_submit = airoha_wfo_mt76_tx_submit,
    .rx_submit = airoha_wfo_mt76_rx_submit,
    .get_caps = airoha_wfo_dp_get_caps,
};
static bool airoha_wfo_dp_registered;
#endif

static int __init airoha_wfo_init(void)
{
    struct airoha_wfo_dev *w;
    unsigned int i;
    int ret;

    BUILD_BUG_ON(sizeof(struct airoha_wfo_site_uapi) !=
                 sizeof(struct npu_wfo_site));
    BUILD_BUG_ON(WFO_IFTYPE_AP_VLAN != NL80211_IFTYPE_AP_VLAN);
    w = kzalloc(sizeof(*w), GFP_KERNEL);
    if (!w)
        return -ENOMEM;
    spin_lock_init(&w->lock);
    for (i = 0; i < AIROHA_WFO_WCID_MAX; i++)
        w->sta_map[i] = -1;
    w->base = ioremap(WFO_SHMEM_BASE, WFO_SHMEM_SIZE);
    if (!w->base) {
        kfree(w);
        return -ENOMEM;
    }
    airoha_wfo_g = w;
    ret = misc_register(&airoha_wfo_misc);
    if (ret) {
        airoha_wfo_g = NULL;
        iounmap(w->base);
        kfree(w);
        return ret;
    }
#ifdef AIROHA_SOC_BUS_HAS_WFO_STUB
    if (airoha_wfo_ready(w))
        airoha_wfo_dp_ops_g.caps = airoha_wfo_dp_get_caps();
    ret = airoha_register_wfo_dp_ops(&airoha_wfo_dp_ops_g);
    if (!ret)
        airoha_wfo_dp_registered = true;
    else
        pr_warn("airoha-wfo: airoha_register_wfo_dp_ops failed: %d\n", ret);
#endif
    pr_info("airoha-wfo: mapped shared SRAM, firmware_ready=%d\n",
            airoha_wfo_ready(w));
    return 0;
}

static void __exit airoha_wfo_exit(void)
{
    struct airoha_wfo_dev *w = airoha_wfo_g;

#ifdef AIROHA_SOC_BUS_HAS_WFO_STUB
    if (airoha_wfo_dp_registered) {
        airoha_unregister_wfo_dp_ops(&airoha_wfo_dp_ops_g);
        airoha_wfo_dp_registered = false;
    }
#endif
    misc_deregister(&airoha_wfo_misc);
    airoha_wfo_g = NULL;
    if (w) {
        iounmap(w->base);
        kfree(w);
    }
}

module_init(airoha_wfo_init);
module_exit(airoha_wfo_exit);

MODULE_DESCRIPTION("Airoha OpenNPU WiFi offload site/queue control");
MODULE_LICENSE("GPL");
