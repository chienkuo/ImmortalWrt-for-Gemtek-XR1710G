// SPDX-License-Identifier: GPL-2.0-only
/*
 * Airoha dual PPE flow-offload extension driver.
 *
 * Runs on the AN7581 (PPE1 + PPE2), AN7583 and AN7552.  Owns:
 *   - 8K SRAM per present PPE and a 56K-entry DRAM FOE table in coherent DMA
 *     memory, with 63.5K total usable hash slots (AIROHA_PPE_TOTAL_ENTRIES_MAX)
 *   - aggressive unbind aging (3 s) and bound-flow aging (UDP/TCP 30 s,
 *     TCP FIN 5 s)
 *   - lockless FOE commit: words[1..19] -> dma_wmb -> bfib1 -> dma_wmb ->
 *     DMA cache sync (the DRAM table is coherent; the sync is a no-op)
 *   - L2_BRIDGE / IPv4_HNAPT / IPv6_5T flow construction for LAN<->LAN,
 *     LAN<->WAN and LAN<->PON (resolved through airoha_xpon_dp_ops)
 *   - airoha_ppe_evict_tcont() / airoha_ppe_entries_used() exports
 *   - 1 Hz Port2 IQ / GDMA2 deadlock detector and millisecond cooperative
 *     PSE + QDMA + xPON soft reset workqueue
 *
 * The structs in airoha-soc-specs/include/airoha_foe_hw.h lock the 80-byte
 * silicon layout; this file never treats info_blk2/etype as fixed offsets
 * outside the type switch.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/dma-mapping.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/rcupdate.h>
#include <linux/atomic.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <net/net_namespace.h>

#include "airoha_soc_map.h"
#include "airoha_hw_extra.h"
#include "airoha_foe_hw.h"
#include "airoha_qdma_hw.h"
#include "airoha_xpon_contract.h"
#include "airoha_ppe_export.h"
#include "airoha_soc_bus_export.h"
#include "airoha_dp_local.h"
#include "airoha_ppe_hw_extra.h"

#define PPE_PPE1_OFFSET		0x0c00U
#define PPE_PPE2_OFFSET		0x1c00U
#define PPE_ENTRY_SIZE		sizeof(struct airoha_foe_entry)

struct airoha_ppe {
	struct device *dev;
	void __iomem *fe;		/* 0x1fb50000, 16K */
	void __iomem *qdma0;		/* 0x1fb54000 */
	void __iomem *qdma1;		/* 0x1fb56000 */
	void __iomem *gpon_mac;		/* 0x1fb64000 */
	void __iomem *xgpon_mac;	/* 0x1fb65000 */
	void __iomem *epon_mac;		/* 0x1fb66000 */

	struct mutex lock;		/* table access + aging programming */
	spinlock_t srcmac_lock;		/* source-MAC -> WAN policy table */
	struct airoha_ppe_srcmac_rule srcmac_rules[AIROHA_PPE_MAX_SRCMAC_RULES];
	struct proc_dir_entry *srcmac_proc;
	struct delayed_work iq_work;
	struct work_struct reset_work;
	atomic_t reset_queued;

	bool is_an7581;
	bool ppe2_present;
	bool cooperative;
	u32 num_ppe;
	u32 sram_per_ppe;
	u32 sram_total;
	u32 dram_entries;
	u32 total_entries;
	u32 unbind_age_sec;

	struct airoha_foe_entry *dram;
	dma_addr_t dram_dma;
	size_t dram_bytes;

	/* 1 Hz deadlock detector state */
	u32 prev_ok;
	u32 prev_drop;
	u32 ok_stuck;
	bool stats_seen;
	u32 reset_count;
	u32 last_p2_iq;
	u32 last_total_iq;
	u32 last_rx_ok;
	u32 last_rx_drop;
	unsigned long next_reset_jiffies;
	u32 reset_backoff_sec;
};

static struct airoha_ppe *g_ppe;
static bool allow_destructive_reset;
module_param(allow_destructive_reset, bool, 0644);
MODULE_PARM_DESC(allow_destructive_reset,
		 "Allow disruptive FE+QDMA reset recovery on Port2 IQ deadlock (unsafe while host NAPI owns rings)");

static inline void __iomem *ppe_base(struct airoha_ppe *np, unsigned int ppe)
{
	return np->fe + (ppe ? PPE_PPE2_OFFSET : PPE_PPE1_OFFSET);
}

static inline u32 ppe_rr(struct airoha_ppe *np, unsigned int ppe, u32 off)
{
	return ioread32(ppe_base(np, ppe) + off);
}

static inline void ppe_wr(struct airoha_ppe *np, unsigned int ppe, u32 off,
			  u32 val)
{
	iowrite32(val, ppe_base(np, ppe) + off);
}

static inline void ppe_rmw(struct airoha_ppe *np, unsigned int ppe, u32 off,
			   u32 mask, u32 val)
{
	u32 cur = ppe_rr(np, ppe, off);

	ppe_wr(np, ppe, off, (cur & ~mask) | (val & mask));
}

/* ---------------------------------------------------------------------- */
/* FOE table access                                                       */
/* ---------------------------------------------------------------------- */

/* Caller holds np->lock. */
static int ppe_sram_read_locked(struct airoha_ppe *np, u32 idx,
				struct airoha_foe_entry *e)
{
	unsigned int ppe = idx / np->sram_per_ppe;
	u32 local = idx % np->sram_per_ppe;
	void __iomem *ctl = ppe_base(np, ppe) + PPE_SRAM_CTRL;
	u32 val;
	int i, ret;

	if (ppe >= np->num_ppe)
		return -EINVAL;

	iowrite32(((local << PPE_SRAM_CTRL_ENTRY_SHIFT) &
		   PPE_SRAM_CTRL_ENTRY_MASK) | PPE_SRAM_CTRL_REQ, ctl);
	ret = readl_poll_timeout(ctl, val, val & PPE_SRAM_CTRL_ACK, 10, 1000);
	if (ret)
		return -ETIMEDOUT;
	for (i = 0; i < 20; i++)
		e->words[i] = ioread32(ppe_base(np, ppe) +
				       PPE_SRAM_ENTRY_BASE + (i << 2));
	return 0;
}

/* Caller holds np->lock.  The indirect write bit is defined in mainline
 * airoha_regs.h (PPE_SRAM_CTRL_WR_MASK) and vendor frame_engine.h:557-564;
 * the command sequence is hardware-unverified.
 *
 * Target AN7581/AN7583/AN7552 set PPE_CACHE_NOT_SUPPORT in the vendor
 * support matrix.  On these parts 0x31c/0x320 are the SRAM control/data
 * window; the legacy CAH_CTRL aliases at 0x320 belong to the older
 * 7520/7512/7522/7516 blocks, and every vendor CAH_CTRL call is guarded
 * by !PPE_CACHE_NOT_SUPPORT.  Do not add the spec's 0x4100 cache clear
 * here: it would write the SRAM data window, not a cache command.
 */
static int ppe_sram_write_locked(struct airoha_ppe *np, u32 idx,
				 const struct airoha_foe_entry *e)
{
	unsigned int ppe = idx / np->sram_per_ppe;
	u32 local = idx % np->sram_per_ppe;
	void __iomem *ctl = ppe_base(np, ppe) + PPE_SRAM_CTRL;
	u32 val;
	int i, ret;

	if (ppe >= np->num_ppe)
		return -EINVAL;

	for (i = 0; i < 20; i++)
		iowrite32(e->words[i], ppe_base(np, ppe) +
			  PPE_SRAM_ENTRY_BASE + (i << 2));
	dma_wmb();
	iowrite32(((local << PPE_SRAM_CTRL_ENTRY_SHIFT) &
		   PPE_SRAM_CTRL_ENTRY_MASK) |
		  PPE_SRAM_CTRL_WR | PPE_SRAM_CTRL_REQ, ctl);
	ret = readl_poll_timeout(ctl, val, val & PPE_SRAM_CTRL_ACK, 10, 1000);
	return ret ? -ETIMEDOUT : 0;
}

/* Caller holds np->lock. */
static int ppe_entry_read_locked(struct airoha_ppe *np, u32 idx,
				 struct airoha_foe_entry *e)
{
	if (idx >= np->total_entries)
		return -EINVAL;
	if (idx >= np->sram_total) {
		memcpy(e, &np->dram[idx - np->sram_total], PPE_ENTRY_SIZE);
		dma_rmb();
		return 0;
	}
	return ppe_sram_read_locked(np, idx, e);
}

/*
 * Lockless commit order required by the spec:
 *   payload words[1..19] -> dma_wmb -> bfib1/word0 -> dma_wmb -> cache sync.
 * The DRAM table is coherent DMA, so the sync is a compiler/IO barrier.
 * SRAM entries use the PPE indirect window (per-PPE local index).
 */
static int ppe_entry_write_locked(struct airoha_ppe *np, u32 idx,
				  const struct airoha_foe_entry *e)
{
	if (idx >= np->total_entries)
		return -EINVAL;

	if (idx >= np->sram_total) {
		u32 local;
		struct airoha_foe_entry *slot;
		int w;

		if (np->cooperative || !np->dram)
			return -EOPNOTSUPP;
		local = idx - np->sram_total;
		slot = &np->dram[local];

		for (w = 1; w < 20; w++)
			WRITE_ONCE(slot->words[w], e->words[w]);
		dma_wmb();
		WRITE_ONCE(slot->words[0], e->words[0]);
		dma_wmb();
		dma_sync_single_for_device(np->dev,
					   np->dram_dma + (size_t)local * PPE_ENTRY_SIZE,
					   PPE_ENTRY_SIZE, DMA_TO_DEVICE);
		return 0;
	}
	return ppe_sram_write_locked(np, idx, e);
}

/* ---------------------------------------------------------------------- */
/* Hardware init                                                          */
/* ---------------------------------------------------------------------- */

static void ppe_qdma_antistarvation(struct airoha_ppe *np, void __iomem *q,
				    const char *name, bool is_wan)
{
	static const struct {
		u32 normal_reg;
		u32 dei_reg;
		u16 max;
		u16 min;
	} lan_thr[] = {
		{ AIROHA_QDMA_TXQ_DYN_TOTALTHR, AIROHA_QDMA_TXQ_DEI_TOTALTHR,
		  AIROHA_QDMA_LAN_TOTAL_MAX_THR, AIROHA_QDMA_LAN_TOTAL_MIN_THR },
		{ AIROHA_QDMA_TXQ_DYN_CHNLTHR, AIROHA_QDMA_TXQ_DEI_CHNLTHR,
		  AIROHA_QDMA_LAN_CHNL_MAX_THR, AIROHA_QDMA_LAN_CHNL_MIN_THR },
		{ AIROHA_QDMA_TXQ_DYN_QUEUETHR, AIROHA_QDMA_TXQ_DEI_QUEUETHR,
		  AIROHA_QDMA_QUEUE_MAX_THR, AIROHA_QDMA_QUEUE_MIN_THR },
	}, wan_thr[] = {
		{ AIROHA_QDMA_TXQ_DYN_TOTALTHR, AIROHA_QDMA_TXQ_DEI_TOTALTHR,
		  AIROHA_QDMA_WAN_TOTAL_MAX_THR, AIROHA_QDMA_WAN_TOTAL_MIN_THR },
		{ AIROHA_QDMA_TXQ_DYN_CHNLTHR, AIROHA_QDMA_TXQ_DEI_CHNLTHR,
		  AIROHA_QDMA_WAN_CHNL_MAX_THR, AIROHA_QDMA_WAN_CHNL_MIN_THR },
		{ AIROHA_QDMA_TXQ_DYN_QUEUETHR, AIROHA_QDMA_TXQ_DEI_QUEUETHR,
		  AIROHA_QDMA_QUEUE_MAX_THR, AIROHA_QDMA_QUEUE_MIN_THR },
	};
	u32 lmgr = ioread32(q + AIROHA_QDMA_LMGR_INIT_CFG);
	u32 pool = lmgr & PPE_QDMA_LMGR_NUM_MASK;
	u32 val, cngst_mask, cngst_cfg;
	unsigned int i;

	dev_info(np->dev, "%s HWFWD pool=%u descriptors, lgr_cfg=%#x\n",
		 name, pool, lmgr);

	/* Low watermark is a 16-bit field (shared 0x1004 register). */
	iowrite32(AIROHA_QDMA_HWFWD_LOW_THRH,
		  q + AIROHA_QDMA_HWFWD_LOW_THRH_REG);

	/*
	 * Do not arm legacy 0x1028 PSE_BUF_FLOW_CTRL / ESTIMATE_EN against the
	 * 11-bit CFG1 (0x10d0 = 0x100080 at reset).  Instead, program the full
	 * 16-bit dynamic TXQ congestion bounds (0x10a0..0x10dc) and LAN WRED
	 * (0x1090/94, 0x0080/84), matching patches 982-01, 982-02, and 986-03.
	 */
	val = ioread32(q + AIROHA_QDMA_PSE_BUF_USAGE_CFG);
	val &= ~(AIROHA_QDMA_PSE_BUF_FLOW_CTRL |
		 AIROHA_QDMA_PSE_BUF_ESTIMATE_EN |
		 AIROHA_QDMA_PSE_BUF_FAST_EST);
	iowrite32(val, q + AIROHA_QDMA_PSE_BUF_USAGE_CFG);

	/* Never touch LMGR sizing or DMA pointers; only tune 16K SRAM pools. */
	if (!(lmgr & AIROHA_QDMA_LMGR_RAM_MODE_SRAM) ||
	    pool < AIROHA_QDMA_HWFWD_DSCP_16K) {
		dev_warn(np->dev,
			 "%s HWFWD pool is %u (sram=%u); skipping 16K SRAM congestion/WRED tuning\n",
			 name, pool, !!(lmgr & AIROHA_QDMA_LMGR_RAM_MODE_SRAM));
		return;
	}

	if (!is_wan) {
		for (i = 0; i < ARRAY_SIZE(lan_thr); i++) {
			iowrite32(AIROHA_QDMA_TXQ_CNGST_THR(lan_thr[i].max,
							    lan_thr[i].min),
				  q + lan_thr[i].normal_reg);
			iowrite32(AIROHA_QDMA_TXQ_CNGST_THR(lan_thr[i].max >> 1,
							    lan_thr[i].min >> 1),
				  q + lan_thr[i].dei_reg);
		}
		/* Stage WRED bands & probabilities before enabling WRED_EN. */
		iowrite32(AIROHA_QDMA_TXQ_WRED_CFG_DFLT,
			  q + AIROHA_QDMA_TXQ_WRED_NORM_CFG);
		iowrite32(AIROHA_QDMA_TXQ_WRED_CFG_DFLT,
			  q + AIROHA_QDMA_TXQ_WRED_DEI_CFG);
		iowrite32(AIROHA_QDMA_TXQ_WRED_PROB_DFLT,
			  q + AIROHA_QDMA_TXQ_WRED_NORM_PROB);
		iowrite32(AIROHA_QDMA_TXQ_WRED_PROB_DFLT,
			  q + AIROHA_QDMA_TXQ_WRED_DEI_PROB);
		cngst_mask = AIROHA_QDMA_TXQ_CNGST_DYN_EN |
			     AIROHA_QDMA_TXQ_CNGST_WRED_EN |
			     AIROHA_QDMA_TXQ_CNGST_CFG_TRIGGER |
			     AIROHA_QDMA_TXQ_CNGST_PACKET_TRIGGER |
			     AIROHA_QDMA_TXQ_CNGST_TIME_TRIGGER |
			     AIROHA_QDMA_TXQ_CNGST_TICKSEL_MASK;
		cngst_cfg = AIROHA_QDMA_TXQ_CNGST_DYN_EN |
			    AIROHA_QDMA_TXQ_CNGST_WRED_EN |
			    AIROHA_QDMA_TXQ_CNGST_CFG_TRIGGER |
			    AIROHA_QDMA_TXQ_CNGST_PACKET_TRIGGER |
			    AIROHA_QDMA_TXQ_CNGST_TIME_TRIGGER |
			    AIROHA_QDMA_TXQ_CNGST_TICK_US;
	} else {
		for (i = 0; i < ARRAY_SIZE(wan_thr); i++) {
			iowrite32(AIROHA_QDMA_TXQ_CNGST_THR(wan_thr[i].max,
							    wan_thr[i].min),
				  q + wan_thr[i].normal_reg);
			iowrite32(AIROHA_QDMA_TXQ_CNGST_THR(wan_thr[i].max >> 1,
							    wan_thr[i].min >> 1),
				  q + wan_thr[i].dei_reg);
		}
		cngst_mask = AIROHA_QDMA_TXQ_CNGST_DYN_EN |
			     AIROHA_QDMA_TXQ_CNGST_CFG_TRIGGER |
			     AIROHA_QDMA_TXQ_CNGST_PACKET_TRIGGER |
			     AIROHA_QDMA_TXQ_CNGST_TIME_TRIGGER |
			     AIROHA_QDMA_TXQ_CNGST_TICKSEL_MASK;
		cngst_cfg = AIROHA_QDMA_TXQ_CNGST_DYN_EN |
			    AIROHA_QDMA_TXQ_CNGST_CFG_TRIGGER |
			    AIROHA_QDMA_TXQ_CNGST_PACKET_TRIGGER |
			    AIROHA_QDMA_TXQ_CNGST_TIME_TRIGGER |
			    AIROHA_QDMA_TXQ_CNGST_TICK_US;
	}

	val = ioread32(q + AIROHA_QDMA_TXQ_CNGST_CFG);
	val = (val & ~cngst_mask) | cngst_cfg;
	iowrite32(val, q + AIROHA_QDMA_TXQ_CNGST_CFG);
}

/*
 * Symmetric PPE0/PPE1 egress MTU synchronization (patch 985/190 layout).
 * WAN ports reserve +16 bytes of extra headroom for PPPoE + QinQ framing.
 * In cooperative mode this performs a read/verify check only so the host
 * airoha_eth driver keeps sole ownership of PPE MTU / UPDMEM registers.
 */
static void ppe_sync_mtu(struct airoha_ppe *np, u32 port_idx, u32 mtu,
			 bool is_wan)
{
	u32 reg = AIROHA_PPE_MTU_REG(port_idx);
	u32 shift = AIROHA_PPE_MTU_SHIFT(port_idx);
	u32 mask = AIROHA_PPE_MTU_MASK << shift;
	u32 target = mtu + VLAN_ETH_HLEN + 16U +
		     (is_wan ? AIROHA_PPE_MTU_WAN_EXTRA_HDR : 0U);
	u32 v0, v1;
	unsigned int i;

	if (target > AIROHA_PPE_MTU_MASK)
		target = AIROHA_PPE_MTU_MASK;

	if (np->cooperative) {
		if (np->num_ppe > 1) {
			v0 = (ppe_rr(np, 0, reg) >> shift) & AIROHA_PPE_MTU_MASK;
			v1 = (ppe_rr(np, 1, reg) >> shift) & AIROHA_PPE_MTU_MASK;
			if (v0 != v1)
				dev_warn(np->dev,
					 "PPE0/PPE1 MTU mismatch on fp%u: %u vs %u\n",
					 port_idx, v0, v1);
		}
		return;
	}

	for (i = 0; i < np->num_ppe; i++)
		ppe_rmw(np, i, reg, mask, target << shift);
}

static int ppe_hw_init(struct airoha_ppe *np)
{
	u32 sram_enc = __ffs((np->sram_per_ppe >> 10) ?: 1);
	u32 dram_enc = np->dram_entries ? __ffs((np->dram_entries >> 10) ?: 1) : 0;
	struct airoha_foe_entry zero;
	unsigned int i;
	u32 idx, fc_cfg;

	/* Clear PSE_FC_CFG (0x0098) BIT(23) to unblock Port 7 / CDM4 / NPU pool. */
	fc_cfg = ioread32(np->fe + AIROHA_FE_PSE_FC_CFG_REG);
	if (fc_cfg & AIROHA_FE_PSE_FC_P7_POOL_DIS) {
		iowrite32(fc_cfg & ~AIROHA_FE_PSE_FC_P7_POOL_DIS,
			  np->fe + AIROHA_FE_PSE_FC_CFG_REG);
		dev_info(np->dev, "Cleared PSE_FC_CFG BIT(23) for Port 7 shared pool\n");
	}

	memset(&zero, 0, sizeof(zero));
	for (i = 0; i < np->num_ppe; i++) {
		u32 tb_cfg, hash_cfg;

		ppe_rmw(np, i, AIROHA_PPE_GLO_CFG, PPE_GLO_EN, 0);
		for (idx = 0; idx < np->sram_per_ppe; idx++) {
			int ret = ppe_sram_write_locked(np,
							i * np->sram_per_ppe + idx,
							&zero);
			if (ret)
				return ret;
		}

		ppe_wr(np, i, AIROHA_PPE_TB_BASE,
		       lower_32_bits(np->dram_dma));

		hash_cfg = PPE_TBH_SRAM_EN | PPE_TBH_DRAM_EN |
			   PPE_TBH_SRAM_HASH1_EN |
			   ((1U << PPE_TBH_SRAM_HASH1_MODE_SHIFT) &
			    PPE_TBH_SRAM_HASH1_MODE_MASK) |
			   ((3U << PPE_TBH_DRAM_HASH_MODE_SHIFT) &
			    PPE_TBH_DRAM_HASH_MODE_MASK);
		ppe_wr(np, i, AIROHA_PPE_TB_HASH_CFG, hash_cfg);

		tb_cfg = (((sram_enc & 0x7U) << PPE_TBC_SRAM_NUM_SHIFT) &
			  PPE_TBC_SRAM_NUM_MASK) |
			 (((dram_enc & 0x7U) << PPE_TBC_DRAM_NUM_SHIFT) &
			  PPE_TBC_DRAM_NUM_MASK) |
			 PPE_TBC_ENTRY_SIZE_80B |
			 ((3U << PPE_TBC_SEARCH_MISS_SHIFT) &
			  PPE_TBC_SEARCH_MISS_MASK);
		ppe_rmw(np, i, AIROHA_PPE_TB_CFG,
			PPE_TBC_SRAM_NUM_MASK | PPE_TBC_DRAM_NUM_MASK |
			PPE_TBC_ENTRY_SIZE_BIT | PPE_TBC_SEARCH_MISS_MASK,
			tb_cfg);

		/* 3 s unbind aging, 30 pps minimum packet threshold */
		ppe_wr(np, i, AIROHA_PPE_UNB_AGE,
		       (30U << PPE_UNB_AGE_MIN_SHIFT) |
		       ((np->unbind_age_sec & PPE_UNB_AGE_DELTA_MASK) <<
			PPE_UNB_AGE_DELTA_SHIFT));
		/* bound aging: non-L4/UDP 30 s, TCP 30 s, TCP FIN 5 s */
		ppe_wr(np, i, AIROHA_PPE_BND_AGE_0,
		       (30U << PPE_BND_AGE0_NON_L4_SHIFT) |
		       (30U << PPE_BND_AGE0_UDP_SHIFT));
		ppe_wr(np, i, AIROHA_PPE_BND_AGE_1,
		       (5U << PPE_BND_AGE1_TCP_FIN_SHIFT) |
		       (30U << PPE_BND_AGE1_TCP_SHIFT));
		/* 30 pps bind rate for L2 and L3 flows */
		ppe_wr(np, i, AIROHA_PPE_BNDR,
		       (30U << PPE_BNDR_L2B_SHIFT) | (30U << PPE_BNDR_SHIFT));
		ppe_wr(np, i, AIROHA_PPE_HASH_SEED, PPE_HASH_SEED_VAL);

		ppe_rmw(np, i, AIROHA_PPE_L2B_CFG,
			AIROHA_PPE_L2B_DMAC_EN | AIROHA_PPE_L2B_SMAC_EN |
			AIROHA_PPE_L2B_VID_EN | AIROHA_PPE_L2B_DSCP_EN |
			AIROHA_PPE_L2B_MC_EN | AIROHA_PPE_L2B_BC_EN,
			AIROHA_PPE_L2B_DMAC_EN | AIROHA_PPE_L2B_SMAC_EN |
			AIROHA_PPE_L2B_VID_EN | AIROHA_PPE_L2B_DSCP_EN |
			AIROHA_PPE_L2B_MC_EN | AIROHA_PPE_L2B_BC_EN);

		ppe_rmw(np, i, AIROHA_PPE_FLOW_CFG,
			PPE_FLOW_IP6_5T_ROUTE | PPE_FLOW_IP4_NAT |
			PPE_FLOW_IP4_NAPT,
			PPE_FLOW_IP6_5T_ROUTE | PPE_FLOW_IP4_NAT |
			PPE_FLOW_IP4_NAPT);

		ppe_rmw(np, i, AIROHA_PPE_GLO_CFG, PPE_GLO_EN, PPE_GLO_EN);
	}
	/* Mirror default 1500B MTU across all PPEs (WAN gets +16B PPPoE/QinQ). */
	ppe_sync_mtu(np, AIROHA_FP_GDMA1, 1500U, false);
	ppe_sync_mtu(np, AIROHA_FP_GDMA2, 1500U, true);
	if (np->is_an7581) {
		/*
		 * GDMA3 uses MTU slot 3 (0x308[29:16]) consistently in both
		 * airoha_foe_hw.h and mainline airoha_ppe.c. GDMA4 is omitted
		 * until airoha-soc-specs reconciles AIROHA_FP_GDMA4 (9) vs
		 * mainline REG_PPE_MTU index 7.
		 */
		ppe_sync_mtu(np, AIROHA_FP_GDMA3, 1500U, false);
	}
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Flow construction                                                      */
/* ---------------------------------------------------------------------- */

static void ppe_copy_out_mac(u8 hi[4], u8 lo[2], const u8 *mac)
{
	/* AN7581 FOE MAC words hold big-endian byte values in LE u32/u16 slots. */
	put_unaligned_le32(get_unaligned_be32(mac), hi);
	put_unaligned_le16(get_unaligned_be16(mac + 4), lo);
}

int airoha_ppe_flow_commit(const struct airoha_ppe_flow *f)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	struct airoha_foe_entry e;
	struct airoha_foe_iblk2 iblk2 = { 0 };
	struct airoha_foe_qmap qmap = { 0 };
	struct airoha_pon_egress_target tgt = { 0 };
	u16 hw_etype = 0;
	u32 ts;
	int ret;

	if (!np)
		return -ENODEV;
	if (!f || f->foe_idx >= np->total_entries)
		return -EINVAL;

	memset(&e, 0, sizeof(e));

	switch (f->egress) {
	case AIROHA_PPE_EGRESS_LAN:
		iblk2.fpidx = AIROHA_FP_GDMA1;
		iblk2.fqos = f->enable_ds_hqos ? 1 : 0;
		/* AN7581 LAN egress MUST NEVER set iblk2.fast (patch 986-01). */
		iblk2.fast = 0;
		iblk2.nbq = f->arbiter_slot;
		qmap.channel = f->dsa_port;
		hw_etype = BIT(f->dsa_port);
		break;
	case AIROHA_PPE_EGRESS_SERDES:
		iblk2.fpidx = (f->gdm_id == 4) ? AIROHA_FP_GDMA4 :
						 AIROHA_FP_GDMA3;
		iblk2.fqos = f->is_wan_role ? 1 : 0;
		iblk2.nbq = f->arbiter_slot;
		qmap.channel = f->serdes_chan;
		hw_etype = f->outer_tpid;
		break;
	case AIROHA_PPE_EGRESS_WIFI:
		iblk2.fpidx = AIROHA_FP_WDMA;
		iblk2.fqos = f->wifi_ratelimit ? 1 : 0;
		iblk2.nbq = f->band_idx ? 11 : 10;
		qmap.channel = f->wcid & 0x1f;
		hw_etype = f->wifi_info_word;
		break;
	case AIROHA_PPE_EGRESS_XPON: {
		struct airoha_xpon_dp_ops *ops;

		rcu_read_lock();
		ops = airoha_get_xpon_dp_ops();
		if (!ops || !ops->resolve_egress) {
			rcu_read_unlock();
			return -ENODEV;
		}
		ret = ops->resolve_egress(f->wan_dev, f->uni_vid,
					  f->egress_dscp, &tgt);
		rcu_read_unlock();
		if (ret)
			return ret;
		if (!tgt.valid)
			return -ENETDOWN;
		iblk2.fpidx = AIROHA_FP_GDMA2;
		iblk2.fqos = 1;			/* mandatory QDMA1 HW_FWD */
		qmap.channel = tgt.tcont_channel;
		hw_etype = tgt.gem_or_llid;	/* GEM-ID or LLID -> etype */
		break;
	}
	default:
		return -EOPNOTSUPP;
	}

	qmap.qid = f->qos_queue;
	qmap.ts_id = f->shaper_id;
	iblk2.dscp = f->egress_dscp;
	iblk2.pcp = f->preserve_pbit ? 1 : 0;
	iblk2.port_ag = f->accounting_group & 0x7ff;

	e.bfib1.state = AIROHA_FOE_BIND;
	e.bfib1.pkt_type = f->pkt_type;
	e.bfib1.vlan_layer = f->vlan_count;
	e.bfib1.vpm = f->vpm_mode;
	e.bfib1.psn = f->has_pppoe ? 1 : 0;
	/* Bridged L2 or bridged IP 5-tuple flows must never decrement TTL. */
	e.bfib1.ttl = (f->pkt_type == AIROHA_PKT_L2_BRIDGE || f->is_bridge) ? 0 : 1;
	e.bfib1.ka = 1;

	switch (f->pkt_type) {
	case AIROHA_PKT_L2_BRIDGE:
		ppe_copy_out_mac(e.l2_bridge.in_dmac_hi, e.l2_bridge.in_dmac_lo,
				 f->in_dmac);
		ppe_copy_out_mac(e.l2_bridge.in_smac_hi, e.l2_bridge.in_smac_lo,
				 f->in_smac);
		e.l2_bridge.in_vlan = f->in_vid;
		e.l2_bridge.in_sptag = f->in_sptag;
		e.l2_bridge.qmap = qmap;
		e.l2_bridge.iblk2 = iblk2;
		e.l2_bridge.vlan1 = f->egress_vid1;
		e.l2_bridge.etype = hw_etype;
		e.l2_bridge.vlan2 = f->egress_vid2;
		break;
	case AIROHA_PKT_IPV4_HNAPT:
	case AIROHA_PKT_IPV4_HNAT:
		e.ipv4_hnapt.sip = f->sip;
		e.ipv4_hnapt.dip = f->dip;
		e.ipv4_hnapt.sport = f->sport;
		e.ipv4_hnapt.dport = f->dport;
		e.ipv4_hnapt.iblk2 = iblk2;	/* word 4 (0x10) */
		e.ipv4_hnapt.new_sip = f->new_sip;
		e.ipv4_hnapt.new_dip = f->new_dip;
		e.ipv4_hnapt.new_sport = f->new_sport;
		e.ipv4_hnapt.new_dport = f->new_dport;
		e.ipv4_hnapt.qmap = qmap;	/* word 10 (0x28) */
		e.ipv4_hnapt.vlan1 = f->egress_vid1;
		e.ipv4_hnapt.etype = hw_etype;
		e.ipv4_hnapt.vlan2 = f->egress_vid2;
		e.ipv4_hnapt.pppoe_id = f->pppoe_sid;
		ppe_copy_out_mac(e.ipv4_hnapt.dmac_hi, e.ipv4_hnapt.dmac_lo,
				 f->out_dmac);
		ppe_copy_out_mac(e.ipv4_hnapt.smac_hi, e.ipv4_hnapt.smac_lo,
				 f->out_smac);
		break;
	case AIROHA_PKT_IPV6_5T_ROUTE:
		memcpy(e.ipv6_5t.ipv6_sip, f->ipv6_sip, 16);
		memcpy(e.ipv6_5t.ipv6_dip, f->ipv6_dip, 16);
		e.ipv6_5t.sport = f->sport;
		e.ipv6_5t.dport = f->dport;
		e.ipv6_5t.qmap = qmap;
		e.ipv6_5t.iblk2 = iblk2;	/* word 11 (0x2c) */
		e.ipv6_5t.vlan1 = f->egress_vid1;
		e.ipv6_5t.etype = hw_etype;
		e.ipv6_5t.vlan2 = f->egress_vid2;
		e.ipv6_5t.pppoe_id = f->has_pppoe ? f->pppoe_sid : 0;
		e.ipv6_5t.smac_idx_word = f->smac_idx_word & 0x001fU;
		ppe_copy_out_mac(e.ipv6_5t.dmac_hi, e.ipv6_5t.dmac_lo,
				 f->out_dmac);
		break;
	default:
		return -EOPNOTSUPP;
	}

	mutex_lock(&np->lock);
	/*
	 * Protect existing IPv6 PPPoE session/SMAC metadata from being
	 * clobbered when a partial update omits has_pppoe/pppoe_sid/smac_idx.
	 */
	if (f->pkt_type == AIROHA_PKT_IPV6_5T_ROUTE && !f->has_pppoe &&
	    !f->pppoe_sid && !np->cooperative) {
		struct airoha_foe_entry prev;

		if (!ppe_entry_read_locked(np, f->foe_idx, &prev) &&
		    prev.bfib1.state != AIROHA_FOE_INVALID &&
		    prev.bfib1.pkt_type == AIROHA_PKT_IPV6_5T_ROUTE &&
		    prev.bfib1.psn) {
			e.bfib1.psn = 1;
			e.ipv6_5t.pppoe_id = prev.ipv6_5t.pppoe_id;
			if (!f->smac_idx_word)
				e.ipv6_5t.smac_idx_word = prev.ipv6_5t.smac_idx_word;
		}
	}
	ts = ioread32(np->fe + PPE_FE_FOE_TS_REG) & 0x7fff;
	e.bfib1.time_stamp = ts;
	ret = ppe_entry_write_locked(np, f->foe_idx, &e);
	mutex_unlock(&np->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(airoha_ppe_flow_commit);

int airoha_ppe_flow_remove(u32 foe_idx)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	struct airoha_foe_entry e;
	int ret;

	if (!np)
		return -ENODEV;
	memset(&e, 0, sizeof(e));
	e.bfib1.state = AIROHA_FOE_INVALID;
	mutex_lock(&np->lock);
	ret = ppe_entry_write_locked(np, foe_idx, &e);
	mutex_unlock(&np->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(airoha_ppe_flow_remove);

/* ---------------------------------------------------------------------- */
/* T-CONT eviction and diagnostics                                        */
/* ---------------------------------------------------------------------- */

int airoha_ppe_evict_tcont(u8 tcont_channel, u32 *evicted)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	u32 idx, count = 0;
	int ret = 0;

	if (!np)
		return -ENODEV;

	/*
	 * In cooperative mode, host airoha_eth/airoha_ppe owns the coherent
	 * DRAM FOE table and software foe_flow hash lists. Delegate through
	 * airoha_soc_bus so both 16K SRAM and 32K/48K DRAM entries are evicted
	 * atomically under ppe_lock.
	 */
	if (np->cooperative) {
		const struct airoha_soc_bus_export *bus = airoha_soc_bus_get();

		if (bus) {
			if (bus->ppe_evict_tcont) {
				ret = bus->ppe_evict_tcont(tcont_channel, evicted);
				airoha_soc_bus_put(bus);
				return ret;
			}
			airoha_soc_bus_put(bus);
		}
		dev_warn_once(np->dev,
			      "airoha_soc_bus->ppe_evict_tcont unavailable; evicting SRAM entries only\n");
	}

	mutex_lock(&np->lock);
	for (idx = 0; idx < np->total_entries; idx++) {
		struct airoha_foe_entry e, ne;
		u32 w0, iblk_w, fpidx, chan, type;

		if (ppe_entry_read_locked(np, idx, &e))
			continue;
		w0 = e.words[0];
		if (((w0 >> 28) & 0x3) == AIROHA_FOE_INVALID)
			continue;
		type = (w0 >> 25) & 0x7;
		if (type == AIROHA_PKT_IPV4_HNAPT ||
		    type == AIROHA_PKT_IPV4_HNAT ||
		    type == AIROHA_PKT_IPV4_DSLITE)
			iblk_w = e.words[4];	/* iblk2 at 0x10 */
		else
			iblk_w = e.words[11];	/* iblk2 at 0x2C */
		fpidx = (iblk_w >> 5) & 0xf;
		chan = (e.words[10] >> 11) & 0x1f; /* qmap.channel */
		if (fpidx != AIROHA_FP_GDMA2 || chan != tcont_channel)
			continue;
		ne = e;
		ne.words[0] = w0 & ~(0x3U << 28); /* state = INVALID */
		ret = ppe_entry_write_locked(np, idx, &ne);
		if (ret)
			break;
		count++;
	}
	mutex_unlock(&np->lock);

	if (evicted)
		*evicted = count;
	return ret;
}
EXPORT_SYMBOL_GPL(airoha_ppe_evict_tcont);

u32 airoha_ppe_entries_used(u32 *sram_used, u32 *dram_used)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	u32 idx, sram = 0, dram = 0;

	if (!np)
		return 0;
	mutex_lock(&np->lock);
	for (idx = 0; idx < np->total_entries; idx++) {
		struct airoha_foe_entry e;

		if (ppe_entry_read_locked(np, idx, &e))
			continue;
		if (((e.words[0] >> 28) & 0x3) == AIROHA_FOE_INVALID)
			continue;
		if (idx < np->sram_total)
			sram++;
		else
			dram++;
	}
	mutex_unlock(&np->lock);
	if (sram_used)
		*sram_used = sram;
	if (dram_used)
		*dram_used = dram;
	return sram + dram;
}
EXPORT_SYMBOL_GPL(airoha_ppe_entries_used);

int airoha_ppe_overview_get(struct airoha_ppe_overview *out)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	u32 sram = 0, dram = 0, entries;

	if (!out)
		return -EINVAL;
	if (!np)
		return -ENODEV;
	entries = airoha_ppe_entries_used(&sram, &dram);
	out->entries = entries;
	out->sram_used = sram;
	out->dram_used = dram;
	out->unbind_age = np->unbind_age_sec;
	out->ppe2_present = np->ppe2_present ? 1 : 0;
	return 0;
}
EXPORT_SYMBOL_GPL(airoha_ppe_overview_get);

/* ---------------------------------------------------------------------- */
/* Source-MAC -> WAN policy binding table (/proc/net/airoha_ppe_srcmac)   */
/* ---------------------------------------------------------------------- */

int airoha_ppe_srcmac_set(const u8 *mac, const char *wan_ifname)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	unsigned int i, free_idx = AIROHA_PPE_MAX_SRCMAC_RULES;
	unsigned long flags;
	size_t wlen;

	if (!np)
		return -ENODEV;
	if (!mac || !wan_ifname)
		return -EINVAL;
	wlen = strnlen(wan_ifname, AIROHA_PPE_SRCMAC_WAN_LEN);
	if (!wlen || wlen >= AIROHA_PPE_SRCMAC_WAN_LEN)
		return -EINVAL;

	spin_lock_irqsave(&np->srcmac_lock, flags);
	for (i = 0; i < AIROHA_PPE_MAX_SRCMAC_RULES; i++) {
		if (np->srcmac_rules[i].used &&
		    ether_addr_equal(np->srcmac_rules[i].mac, mac)) {
			strscpy(np->srcmac_rules[i].wan, wan_ifname,
				sizeof(np->srcmac_rules[i].wan));
			spin_unlock_irqrestore(&np->srcmac_lock, flags);
			return 0;
		}
		if (!np->srcmac_rules[i].used &&
		    free_idx == AIROHA_PPE_MAX_SRCMAC_RULES)
			free_idx = i;
	}
	if (free_idx == AIROHA_PPE_MAX_SRCMAC_RULES) {
		spin_unlock_irqrestore(&np->srcmac_lock, flags);
		return -ENOSPC;
	}
	np->srcmac_rules[free_idx].used = true;
	memcpy(np->srcmac_rules[free_idx].mac, mac, ETH_ALEN);
	strscpy(np->srcmac_rules[free_idx].wan, wan_ifname,
		sizeof(np->srcmac_rules[free_idx].wan));
	spin_unlock_irqrestore(&np->srcmac_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(airoha_ppe_srcmac_set);

int airoha_ppe_srcmac_del(const u8 *mac)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	unsigned int i;
	unsigned long flags;
	bool found = false;

	if (!np)
		return -ENODEV;
	if (!mac)
		return -EINVAL;

	spin_lock_irqsave(&np->srcmac_lock, flags);
	for (i = 0; i < AIROHA_PPE_MAX_SRCMAC_RULES; i++) {
		if (np->srcmac_rules[i].used &&
		    ether_addr_equal(np->srcmac_rules[i].mac, mac)) {
			memset(&np->srcmac_rules[i], 0,
			       sizeof(np->srcmac_rules[i]));
			found = true;
		}
	}
	spin_unlock_irqrestore(&np->srcmac_lock, flags);
	return found ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(airoha_ppe_srcmac_del);

int airoha_ppe_srcmac_lookup(const u8 *mac, char *wan_out, size_t out_len)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	unsigned int i;
	unsigned long flags;

	if (!np)
		return -ENODEV;
	if (!mac || !wan_out || !out_len)
		return -EINVAL;

	spin_lock_irqsave(&np->srcmac_lock, flags);
	for (i = 0; i < AIROHA_PPE_MAX_SRCMAC_RULES; i++) {
		if (np->srcmac_rules[i].used &&
		    ether_addr_equal(np->srcmac_rules[i].mac, mac)) {
			strscpy(wan_out, np->srcmac_rules[i].wan, out_len);
			spin_unlock_irqrestore(&np->srcmac_lock, flags);
			return 0;
		}
	}
	spin_unlock_irqrestore(&np->srcmac_lock, flags);
	return -ENOENT;
}
EXPORT_SYMBOL_GPL(airoha_ppe_srcmac_lookup);

static int ppe_srcmac_parse_addr(const char *s, u8 mac[ETH_ALEN])
{
	unsigned int b[ETH_ALEN];
	int i;

	if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x",
		   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != ETH_ALEN)
		return -EINVAL;
	for (i = 0; i < ETH_ALEN; i++) {
		if (b[i] > 0xffU)
			return -EINVAL;
		mac[i] = (u8)b[i];
	}
	return 0;
}

static int ppe_srcmac_proc_show(struct seq_file *m, void *v)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	unsigned int i;
	unsigned long flags;

	if (!np)
		return 0;
	spin_lock_irqsave(&np->srcmac_lock, flags);
	for (i = 0; i < AIROHA_PPE_MAX_SRCMAC_RULES; i++) {
		if (!np->srcmac_rules[i].used)
			continue;
		seq_printf(m, "mac=%pM wan=%s\n",
			   np->srcmac_rules[i].mac, np->srcmac_rules[i].wan);
	}
	spin_unlock_irqrestore(&np->srcmac_lock, flags);
	return 0;
}

static ssize_t ppe_srcmac_proc_write(struct file *file, const char __user *ubuf,
				     size_t count, loff_t *ppos)
{
	struct airoha_ppe *np = READ_ONCE(g_ppe);
	char line[64], mac_str[20], wan_str[AIROHA_PPE_SRCMAC_WAN_LEN];
	u8 mac[ETH_ALEN];
	unsigned long flags;
	int ret;

	if (!np)
		return -ENODEV;
	if (!count || count >= sizeof(line))
		return -EINVAL;
	if (copy_from_user(line, ubuf, count))
		return -EFAULT;
	line[count] = '\0';

	if (!strncmp(line, "clear", 5)) {
		spin_lock_irqsave(&np->srcmac_lock, flags);
		memset(np->srcmac_rules, 0, sizeof(np->srcmac_rules));
		spin_unlock_irqrestore(&np->srcmac_lock, flags);
		return count;
	}
	if (sscanf(line, "add %19s %15s", mac_str, wan_str) == 2) {
		if (ppe_srcmac_parse_addr(mac_str, mac))
			return -EINVAL;
		ret = airoha_ppe_srcmac_set(mac, wan_str);
		return ret ? ret : (ssize_t)count;
	}
	if (sscanf(line, "del %19s", mac_str) == 1) {
		if (ppe_srcmac_parse_addr(mac_str, mac))
			return -EINVAL;
		ret = airoha_ppe_srcmac_del(mac);
		return ret ? ret : (ssize_t)count;
	}
	return -EINVAL;
}

static int ppe_srcmac_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, ppe_srcmac_proc_show, NULL);
}

static const struct proc_ops ppe_srcmac_proc_ops = {
	.proc_open = ppe_srcmac_proc_open,
	.proc_read = seq_read,
	.proc_write = ppe_srcmac_proc_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* ---------------------------------------------------------------------- */
/* Port2 IQ / GDMA2 deadlock detector and cooperative soft reset          */
/* ---------------------------------------------------------------------- */

static bool ppe_iq_deadlocked(struct airoha_ppe *np)
{
	u32 sta2 = ioread32(np->fe + PPE_PSE_PORT_Q_USE_STA2_REG);
	u32 sta1 = ioread32(np->fe + PPE_PSE_IQ_STA1_REG);
	u32 st2 = ioread32(np->fe + PPE_PSE_IQ_STA2_REG);
	u32 p2 = (sta2 >> PPE_PSE_P2_IQ_SHIFT) & PPE_PSE_P2_IQ_MASK;
	u32 total = ((sta1 >> PPE_PSE_IQ_P0_SHIFT) & 0xff) +
		    ((sta1 >> PPE_PSE_IQ_P1_SHIFT) & 0xff) +
		    ((sta1 >> PPE_PSE_IQ_P2_SHIFT) & 0xff) +
		    ((st2 >> PPE_PSE_IQ_P4_SHIFT) & 0xff) +
		    ((st2 >> PPE_PSE_IQ_P5_SHIFT) & 0xff) +
		    ((st2 >> PPE_PSE_IQ_P6_SHIFT) & 0xff);
	u32 ok = ioread32(np->fe + AIROHA_FE_GDMA2_RX_OKCNT_REG);
	u32 drop = ioread32(np->fe + AIROHA_FE_GDMA2_RX_OVDROPCNT_REG);
	bool cond, rising;

	np->last_p2_iq = p2;
	np->last_total_iq = total;
	np->last_rx_ok = ok;
	np->last_rx_drop = drop;

	if (np->stats_seen && ok == np->prev_ok)
		np->ok_stuck++;
	else
		np->ok_stuck = 0;

	cond = p2 >= AIROHA_PSE_IQ_DEADLOCK_THRESHOLD ||
	       total > AIROHA_PSE_TOTAL_IQ_THRESHOLD;
	rising = np->stats_seen && drop > np->prev_drop;
	np->prev_ok = ok;
	np->prev_drop = drop;
	np->stats_seen = true;

	return cond && np->ok_stuck >= 2 && rising;
}

static void ppe_iq_work(struct work_struct *work)
{
	struct airoha_ppe *np = container_of(to_delayed_work(work),
					     struct airoha_ppe, iq_work);

	if (READ_ONCE(g_ppe) && ppe_iq_deadlocked(np) &&
	    time_after_eq(jiffies, np->next_reset_jiffies)) {
		if (atomic_cmpxchg(&np->reset_queued, 0, 1) == 0)
			schedule_work(&np->reset_work);
	}
	if (READ_ONCE(g_ppe))
		schedule_delayed_work(&np->iq_work, HZ);
}

static void ppe_reset_work(struct work_struct *work)
{
	struct airoha_ppe *np = container_of(work, struct airoha_ppe, reset_work);
	void __iomem *q0 = np->qdma0, *q1 = np->qdma1;
	u32 glb0, glb1, tx1, tx2, fwd1, fwd2, gpon_st = 0, xg_st = 0, epon_st = 0, val;
	enum airoha_pon_mode active_mode = AIROHA_PON_OFF;
	struct airoha_xpon_dp_ops *xpon_ops;
	int ret, i;

	/* Guard against the platform being removed mid-reset or host owning rings. */
	if (!READ_ONCE(g_ppe)) {
		atomic_set(&np->reset_queued, 0);
		return;
	}
	if (np->cooperative || !allow_destructive_reset) {
		dev_warn_ratelimited(np->dev,
				     "Port2 IQ deadlock detected (p2=%u total=%u ok=%u drop=%u); skipping direct FE/QDMA reset (cooperative=%u allow_destructive_reset=%u)\n",
				     np->last_p2_iq, np->last_total_iq,
				     np->last_rx_ok, np->last_rx_drop,
				     np->cooperative, allow_destructive_reset);
		atomic_set(&np->reset_queued, 0);
		return;
	}

	rcu_read_lock();
	xpon_ops = airoha_get_xpon_dp_ops();
	if (xpon_ops && xpon_ops->get_active_mode)
		active_mode = xpon_ops->get_active_mode();
	rcu_read_unlock();

	mutex_lock(&np->lock);

	/* 1. stop QDMA0/QDMA1 DMA */
	glb0 = ioread32(q0 + AIROHA_QDMA_GLB_CFG);
	glb1 = ioread32(q1 + AIROHA_QDMA_GLB_CFG);
	iowrite32(glb0 & ~(AIROHA_QDMA_GLB_TX_DMA_EN |
			   AIROHA_QDMA_GLB_RX_DMA_EN),
		  q0 + AIROHA_QDMA_GLB_CFG);
	iowrite32(glb1 & ~(AIROHA_QDMA_GLB_TX_DMA_EN |
			   AIROHA_QDMA_GLB_RX_DMA_EN),
		  q1 + AIROHA_QDMA_GLB_CFG);

	/*
	 * 2. Stop ONLY the currently clocked/selected PON MAC engine.
	 * Touching an unclocked PON MAC engine on AN758x hangs RBUS.
	 */
	switch (active_mode) {
	case AIROHA_PON_GPON:
		gpon_st = ioread32(np->gpon_mac + AIROHA_GPON_MBI_MPI_STOP_OFS);
		iowrite32(gpon_st | AIROHA_GPON_MAC_TX_STOP_BITS,
			  np->gpon_mac + AIROHA_GPON_MBI_MPI_STOP_OFS);
		break;
	case AIROHA_PON_XGPON:
	case AIROHA_PON_XGSPON:
		xg_st = ioread32(np->xgpon_mac + AIROHA_XGPON_MBI_MPI_STOP_V2_OFS);
		iowrite32(xg_st | AIROHA_XGPON_TX_STOP_BITS,
			  np->xgpon_mac + AIROHA_XGPON_MBI_MPI_STOP_V2_OFS);
		break;
	case AIROHA_PON_EPON_1G:
	case AIROHA_PON_10GEPON_ASY:
	case AIROHA_PON_10GEPON_SYM:
		epon_st = ioread32(np->epon_mac + AIROHA_EPON_GLB_CFG_OFS);
		iowrite32(epon_st | AIROHA_EPON_MAC_TX_STOP_BITS,
			  np->epon_mac + AIROHA_EPON_GLB_CFG_OFS);
		if ((epon_st & AIROHA_EPON_MAC_TX_STOP_BITS) !=
		    AIROHA_EPON_MAC_TX_STOP_BITS)
			readl_poll_timeout(np->epon_mac + AIROHA_EPON_GLB_STS1_OFS,
					   val,
					   (val & AIROHA_EPON_MAC_GLB_STS1_MBI_STOP_DONE) &&
					   (val & AIROHA_EPON_MAC_GLB_STS1_MPI_STOP_DONE),
					   10, 1000);
		break;
	default:
		break;
	}

	/* 3. save forwarding config and clear GDM1/GDM2 TXCHN_EN */
	fwd1 = ioread32(np->fe + AIROHA_FE_GDMA1_FWD_CFG_REG);
	fwd2 = ioread32(np->fe + AIROHA_FE_GDMA2_FWD_CFG_REG);
	tx1 = ioread32(np->fe + AIROHA_FE_GDMA1_TXCHN_EN_REG);
	tx2 = ioread32(np->fe + AIROHA_FE_GDMA2_TXCHN_EN_REG);
	iowrite32(0, np->fe + AIROHA_FE_GDMA1_TXCHN_EN_REG);
	iowrite32(0, np->fe + AIROHA_FE_GDMA2_TXCHN_EN_REG);

	/* 4. pulse FE_RST_GLO and release it */
	val = ioread32(np->fe + AIROHA_FE_RST_GLO_REG);
	iowrite32(val | AIROHA_FE_RST_GLO_FE_RST,
		  np->fe + AIROHA_FE_RST_GLO_REG);
	wmb();
	udelay(50);
	iowrite32(val & ~AIROHA_FE_RST_GLO_FE_RST,
		  np->fe + AIROHA_FE_RST_GLO_REG);
	wmb();

	/* 5. qdma_soft_reset(LAN & WAN) and verify free descriptors */
	for (i = 0; i < 2; i++) {
		void __iomem *q = i ? q1 : q0;
		u32 pool = ioread32(q + AIROHA_QDMA_LMGR_INIT_CFG) &
			   PPE_QDMA_LMGR_NUM_MASK;

		val = ioread32(q + AIROHA_QDMA_GLB_CFG);
		iowrite32(val | PPE_QDMA_GLB_RESET, q + AIROHA_QDMA_GLB_CFG);
		ret = readl_poll_timeout(q + AIROHA_QDMA_GLB_CFG, val,
					 val & PPE_QDMA_GLB_RESET_DONE,
					 10, 5000);
		if (ret)
			dev_warn(np->dev, "QDMA%d reset done timeout\n", i);
		ret = readl_poll_timeout(q + AIROHA_QDMA_LMGR_FREE_DSCP_CNT,
					 val,
					 (val & AIROHA_QDMA_LMGR_FREE_MASK) >= pool,
					 10, 5000);
		if (ret)
			dev_warn(np->dev,
				 "QDMA%d free descriptor count did not recover (%u/%u)\n",
				 i, val & AIROHA_QDMA_LMGR_FREE_MASK, pool);
	}

	/* 6. restore original forwarding config and TX channel enables */
	iowrite32(fwd1, np->fe + AIROHA_FE_GDMA1_FWD_CFG_REG);
	iowrite32(fwd2, np->fe + AIROHA_FE_GDMA2_FWD_CFG_REG);
	iowrite32(tx1, np->fe + AIROHA_FE_GDMA1_TXCHN_EN_REG);
	iowrite32(tx2, np->fe + AIROHA_FE_GDMA2_TXCHN_EN_REG);

	/* 7. resume QDMA and restore prior PON MAC stop bits */
	iowrite32((glb0 & ~PPE_QDMA_GLB_RESET) |
		  AIROHA_QDMA_GLB_TX_DMA_EN | AIROHA_QDMA_GLB_RX_DMA_EN,
		  q0 + AIROHA_QDMA_GLB_CFG);
	iowrite32((glb1 & ~PPE_QDMA_GLB_RESET) |
		  AIROHA_QDMA_GLB_TX_DMA_EN | AIROHA_QDMA_GLB_RX_DMA_EN,
		  q1 + AIROHA_QDMA_GLB_CFG);

	switch (active_mode) {
	case AIROHA_PON_GPON:
		iowrite32(gpon_st, np->gpon_mac + AIROHA_GPON_MBI_MPI_STOP_OFS);
		break;
	case AIROHA_PON_XGPON:
	case AIROHA_PON_XGSPON:
		iowrite32(xg_st, np->xgpon_mac + AIROHA_XGPON_MBI_MPI_STOP_V2_OFS);
		break;
	case AIROHA_PON_EPON_1G:
	case AIROHA_PON_10GEPON_ASY:
	case AIROHA_PON_10GEPON_SYM:
		iowrite32(epon_st, np->epon_mac + AIROHA_EPON_GLB_CFG_OFS);
		break;
	default:
		break;
	}

	np->reset_count++;
	np->reset_backoff_sec = min_t(u32, (np->reset_backoff_sec ?: 2U) * 2U, 60U);
	np->next_reset_jiffies = jiffies + msecs_to_jiffies(np->reset_backoff_sec * 1000U);
	dev_warn(np->dev,
		 "cooperative PSE+QDMA+xPON soft reset #%u completed\n",
		 np->reset_count);
	mutex_unlock(&np->lock);
	atomic_set(&np->reset_queued, 0);
}

/* ---------------------------------------------------------------------- */
/* Probe / remove                                                         */
/* ---------------------------------------------------------------------- */

static int ppe_probe(struct platform_device *pdev)
{
	const struct device_node *of = pdev->dev.of_node;
	struct airoha_ppe *np;
	int ret;

	np = devm_kzalloc(&pdev->dev, sizeof(*np), GFP_KERNEL);
	if (!np)
		return -ENOMEM;
	np->dev = &pdev->dev;
	np->unbind_age_sec = 3;

	np->is_an7581 = of_device_is_compatible(of, "airoha,en7581-ppe") ||
			of_device_is_compatible(of, "airoha,an7581-ppe");
	np->ppe2_present = np->is_an7581;
	np->num_ppe = np->ppe2_present ? 2 : 1;
	np->sram_per_ppe = AIROHA_PPE_SRAM_ENTRIES_8K;
	np->sram_total = np->sram_per_ppe * np->num_ppe;
	np->dram_entries = AIROHA_PPE_DRAM_ENTRIES_32K;
	np->total_entries = min_t(u32, np->sram_total + np->dram_entries,
				  AIROHA_PPE_TOTAL_ENTRIES_MAX);

	mutex_init(&np->lock);
	spin_lock_init(&np->srcmac_lock);
	INIT_DELAYED_WORK(&np->iq_work, ppe_iq_work);
	INIT_WORK(&np->reset_work, ppe_reset_work);
	atomic_set(&np->reset_queued, 0);

	np->fe = devm_ioremap(&pdev->dev, AIROHA_FE_BASE, 0x4000);
	np->qdma0 = devm_ioremap(&pdev->dev, AIROHA_QDMA0_LAN_BASE, 0x2000);
	np->qdma1 = devm_ioremap(&pdev->dev, AIROHA_QDMA1_WAN_BASE, 0x2000);
	np->gpon_mac = devm_ioremap(&pdev->dev, AIROHA_GPON_MAC_BASE, 0x1000);
	np->xgpon_mac = devm_ioremap(&pdev->dev, AIROHA_XGPON_MAC_BASE, 0x1000);
	np->epon_mac = devm_ioremap(&pdev->dev, AIROHA_EPON_MAC_BASE, 0x1000);
	if (!np->fe || !np->qdma0 || !np->qdma1 || !np->gpon_mac ||
	    !np->xgpon_mac || !np->epon_mac)
		return -ENOMEM;

	np->cooperative = !!(ioread32(ppe_base(np, 0) + AIROHA_PPE_GLO_CFG) &
			     PPE_GLO_EN);
	if (np->cooperative) {
		/*
		 * Host airoha_eth/airoha_ppe already owns PPE TB_BASE and its
		 * coherent DRAM FOE pool: keep host configuration intact and
		 * restrict direct entry walks to SRAM only.
		 */
		np->dram_entries = 0;
		np->total_entries = np->sram_total;
		np->unbind_age_sec = (ioread32(ppe_base(np, 0) + AIROHA_PPE_UNB_AGE) >>
				      PPE_UNB_AGE_DELTA_SHIFT) &
				     PPE_UNB_AGE_DELTA_MASK;
	} else {
		ret = dma_set_mask_and_coherent(np->dev, DMA_BIT_MASK(32));
		if (ret)
			return ret;

		np->dram_bytes = (size_t)np->dram_entries * PPE_ENTRY_SIZE;
		np->dram = dma_alloc_coherent(np->dev, np->dram_bytes,
					      &np->dram_dma, GFP_KERNEL);
		if (!np->dram)
			return -ENOMEM;
		memset(np->dram, 0, np->dram_bytes);

		ret = ppe_hw_init(np);
		if (ret)
			goto err_free;
	}

	ppe_qdma_antistarvation(np, np->qdma0, "QDMA0", false);
	ppe_qdma_antistarvation(np, np->qdma1, "QDMA1", true);
	if (np->cooperative) {
		ppe_sync_mtu(np, AIROHA_FP_GDMA1, 1500U, false);
		ppe_sync_mtu(np, AIROHA_FP_GDMA2, 1500U, true);
		if (np->is_an7581)
			ppe_sync_mtu(np, AIROHA_FP_GDMA3, 1500U, false);
	}

	WRITE_ONCE(g_ppe, np);
	platform_set_drvdata(pdev, np);
	np->srcmac_proc = proc_create("airoha_ppe_srcmac", 0644,
				      init_net.proc_net, &ppe_srcmac_proc_ops);
	schedule_delayed_work(&np->iq_work, HZ);
	dev_info(np->dev,
		 "PPE%u %s mode: %u SRAM (%u/PPE) + %u DRAM, %u usable entries, unbind age %us\n",
		 np->num_ppe, np->cooperative ? "cooperative" : "standalone",
		 np->sram_total, np->sram_per_ppe, np->dram_entries,
		 np->total_entries, np->unbind_age_sec);
	return 0;

err_free:
	if (np->dram)
		dma_free_coherent(np->dev, np->dram_bytes, np->dram,
				  np->dram_dma);
	return ret;
}

static void ppe_remove(struct platform_device *pdev)
{
	struct airoha_ppe *np = platform_get_drvdata(pdev);

	if (!np)
		return;
	if (np->srcmac_proc)
		proc_remove(np->srcmac_proc);
	WRITE_ONCE(g_ppe, NULL);
	cancel_delayed_work_sync(&np->iq_work);
	cancel_work_sync(&np->reset_work);
	if (!np->cooperative) {
		unsigned int i;
		u32 val;

		for (i = 0; i < np->num_ppe; i++) {
			ppe_rmw(np, i, AIROHA_PPE_GLO_CFG, PPE_GLO_EN, 0);
			readl_poll_timeout(ppe_base(np, i) + AIROHA_PPE_GLO_CFG,
					   val, !(val & BIT(31)), 10, 1000);
			ppe_rmw(np, i, AIROHA_PPE_TB_HASH_CFG,
				PPE_TBH_SRAM_EN | PPE_TBH_DRAM_EN, 0);
			ppe_wr(np, i, AIROHA_PPE_TB_BASE, 0);
		}
	}
	if (np->dram)
		dma_free_coherent(np->dev, np->dram_bytes, np->dram,
				  np->dram_dma);
	mutex_destroy(&np->lock);
}

static const struct of_device_id ppe_of_match[] = {
	{ .compatible = "airoha,en7581-ppe" },
	{ .compatible = "airoha,an7581-ppe" },
	{ .compatible = "airoha,en7583-ppe" },
	{ .compatible = "airoha,an7583-ppe" },
	{ .compatible = "airoha,en7552-ppe" },
	{ .compatible = "airoha,an7552-ppe" },
	{ .compatible = "airoha,airoha-ppe" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ppe_of_match);

static struct platform_driver ppe_driver = {
	.probe = ppe_probe,
	.remove = ppe_remove,
	.driver = {
		.name = "airoha-ppe-ext",
		.of_match_table = ppe_of_match,
	},
};
module_platform_driver(ppe_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Airoha dual PPE flow-offload extension, T-CONT eviction and Port2 IQ guardian");
