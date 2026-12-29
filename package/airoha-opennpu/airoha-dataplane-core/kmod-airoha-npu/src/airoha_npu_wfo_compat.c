// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clean-room OpenNPU compat backend for the mainline airoha_npu host API.
 *
 * mt76's NPU/WED WLAN offload path calls the mainline airoha_npu API
 * (airoha_npu_get(), airoha_npu_wlan_*() and npu->ops).  On the XR1710G the
 * mainline npu node is disabled and the NPU is driven by the clean-room
 * kmod-airoha-npu (npu@1e800000), so airoha_npu_get() fails and the whole
 * mt76 NPU path stays inactive.
 *
 * This backend is registered with airoha_npu_register_compat()
 * (see drivers/net/ethernet/airoha/airoha_npu.c) and presents that API on
 * top of the clean-room NPU:
 *   - WLAN mailbox messages go through airoha_npu_wlan_mbox_compat()
 *     (mainline-compat message format, NPU_FUNC_WIFI on hart 0)
 *   - WLAN queue / IRQ registers are reached through a regmap over the NPU
 *     register window at 0x1e900000 (same offsets as mainline airoha_npu)
 *   - the six WLAN IRQ lines are the last entries of the npu DT irq list
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_reserved_mem.h>
#include <linux/regmap.h>
#include <linux/io.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/unaligned.h>
#include <linux/soc/airoha/airoha_offload.h>

#define WFO_NPU_WINDOW_BASE	0x1e900000UL
#define WFO_NPU_WINDOW_SIZE	0x313000UL

/* WLAN register block — identical to mainline drivers/net/ethernet/airoha/airoha_npu.c */
#define WFO_NPU_WLAN_BASE_ADDR	0x30d000UL
#define WFO_REG_IRQ_STATUS	(WFO_NPU_WLAN_BASE_ADDR + 0x030UL)
#define WFO_REG_IRQ_RXDONE(_n)	(WFO_NPU_WLAN_BASE_ADDR + ((_n) << 2) + 0x034UL)
#define WFO_NPU_IRQ_RX_MASK(_n)	((_n) == 1 ? BIT(17) : BIT(16))
#define WFO_REG_TX_BASE(_n)	(WFO_NPU_WLAN_BASE_ADDR + ((_n) << 4) + 0x080UL)
#define WFO_REG_RX_BASE(_n)	(WFO_NPU_WLAN_BASE_ADDR + ((_n) << 4) + 0x180UL)

#define WFO_WLAN_OP_SET		1U
#define WFO_WLAN_OP_GET		3U

extern int airoha_npu_wlan_mbox_compat(unsigned int ifindex, unsigned int func_type,
				       unsigned int func_id, const void *data,
				       unsigned int data_len, void *reply,
				       unsigned int reply_cap, unsigned int *ret_status);
extern struct device *airoha_npu_compat_device(void);

static struct airoha_npu *wfo_compat_npu;

static int wfo_compat_mbox(u32 ifindex, u32 ftype, u32 fid,
			   const void *data, u32 data_len,
			   void *reply, u32 reply_cap)
{
	u32 status = 0;
	int ret;

	ret = airoha_npu_wlan_mbox_compat(ifindex, ftype, fid, data, data_len,
					  reply, reply_cap, &status);
	if (ret)
		return ret;
	return status == 1U ? 0 : -EIO;
}

static int wfo_compat_wlan_send_msg(struct airoha_npu *npu, int ifindex,
				    enum airoha_npu_wlan_set_cmd cmd,
				    void *data, int data_len, gfp_t gfp)
{
	return wfo_compat_mbox(ifindex, WFO_WLAN_OP_SET, cmd, data, data_len,
			       NULL, 0);
}

static int wfo_compat_wlan_get_msg(struct airoha_npu *npu, int ifindex,
				   enum airoha_npu_wlan_get_cmd cmd,
				   void *data, int data_len, gfp_t gfp)
{
	u8 zero[240];

	if (data_len <= 0 || data_len > (int)sizeof(zero))
		return -EMSGSIZE;
	memset(zero, 0, data_len);
	return wfo_compat_mbox(ifindex, WFO_WLAN_OP_GET, cmd, zero, data_len,
			       data, data_len);
}

static int wfo_compat_set_rmem(struct airoha_npu *npu, int ifindex,
			       const char *name, enum airoha_npu_wlan_set_cmd cmd)
{
	struct resource res;
	u32 val;
	int err;

	err = of_reserved_mem_region_to_resource_byname(npu->dev->of_node, name,
							&res);
	if (err)
		return err;
	/* Raw PA by FW contract: backend_mt7996_ctrl.c rejects v0 >=
	 * 0xC0000000 for these pools, i.e. it expects the 0x8xxxxxxx
	 * spelling and does its own window translation. */
	val = (u32)res.start;
	dev_info(npu->dev, "wfo rmem %s pa=0x%08x\n", name, val);
	return wfo_compat_mbox(ifindex, WFO_WLAN_OP_SET, cmd, &val,
			       sizeof(val), NULL, 0);
}

static int wfo_compat_wlan_init_memory(struct airoha_npu *npu)
{
	u32 val = 0;
	int err;

	err = wfo_compat_mbox(1, WFO_WLAN_OP_SET,
			      WLAN_FUNC_SET_WAIT_NPU_BAND0_ONCPU,
			      &val, sizeof(val), NULL, 0);
	if (err)
		return err;

	err = wfo_compat_set_rmem(npu, 0, "tx-bufid",
				  WLAN_FUNC_SET_WAIT_TX_BUF_CHECK_ADDR);
	if (err)
		return err;
	err = wfo_compat_set_rmem(npu, 0, "pkt",
				  WLAN_FUNC_SET_WAIT_PKT_BUF_ADDR);
	if (err)
		return err;
	err = wfo_compat_set_rmem(npu, 0, "tx-pkt",
				  WLAN_FUNC_SET_WAIT_TX_PKT_BUF_ADDR);
	if (err)
		return err;
	err = wfo_compat_set_rmem(npu, 0, "ba",
				  WLAN_FUNC_SET_WAIT_DRAM_BA_NODE_ADDR);
	if (err)
		return err;

	return wfo_compat_mbox(0, WFO_WLAN_OP_SET,
			       WLAN_FUNC_SET_WAIT_IS_FORCE_TO_CPU,
			       &val, sizeof(val), NULL, 0);
}

static u32 wfo_compat_get_queue_addr(struct airoha_npu *npu, int qid, bool xmit)
{
	if (xmit)
		return WFO_REG_TX_BASE(qid + 2);
	return WFO_REG_RX_BASE(qid);
}

static void wfo_compat_set_irq_status(struct airoha_npu *npu, u32 val)
{
	regmap_write(npu->regmap, WFO_REG_IRQ_STATUS, val);
}

static u32 wfo_compat_get_irq_status(struct airoha_npu *npu, int q)
{
	u32 val = 0;

	regmap_read(npu->regmap, WFO_REG_IRQ_STATUS, &val);
	return val;
}

static void wfo_compat_enable_irq(struct airoha_npu *npu, int q)
{
	regmap_set_bits(npu->regmap, WFO_REG_IRQ_RXDONE(q),
			WFO_NPU_IRQ_RX_MASK(q));
}

static void wfo_compat_disable_irq(struct airoha_npu *npu, int q)
{
	regmap_clear_bits(npu->regmap, WFO_REG_IRQ_RXDONE(q),
			  WFO_NPU_IRQ_RX_MASK(q));
}

/*
 * r34 probe: trace every queue-block write whose value looks like a
 * memory address.  The MT7996 reads these queue registers through the
 * NPU register window and issues PCIe DMAs at the addresses they hold;
 * a value outside the chip-decodable window produces exactly the
 * observed T~82s Completion-Timeout storm.  Log bus-view, raw-PA and
 * NPU-SRAM spellings so the fatal base is named in dmesg.
 */
static int wfo_compat_reg_read(void *context, unsigned int reg,
			       unsigned int *val)
{
	void __iomem *base = context;

	*val = readl(base + reg);
	return 0;
}

static int wfo_compat_reg_write(void *context, unsigned int reg,
				unsigned int val)
{
	void __iomem *base = context;

	writel(val, base + reg);

	if ((val >= 0x08000000U && val < 0x0A000000U) ||
	    (val >= 0x01000000U && val < 0x40000000U) ||
	    val >= 0x80000000U)
		pr_info_ratelimited("npuq wr 0x%05x = 0x%08x\n", reg, val);
	return 0;
}

static const struct regmap_config wfo_compat_regmap_config = {
	.name		= "airoha-npu-compat",
	.reg_bits	= 32,
	.val_bits	= 32,
	.reg_stride	= 4,
	.disable_locking = true,
	.reg_read	= wfo_compat_reg_read,
	.reg_write	= wfo_compat_reg_write,
};

static struct airoha_npu *wfo_compat_get(struct device *dev)
{
	struct device *npudev;
	struct airoha_npu *npu;
	struct regmap *regmap;
	void __iomem *base;
	int i, err;

	/*
	 * Only the MT7996 PCI function (its DT node carries the airoha,eth
	 * phandle) is served here; the ethernet/PPE side must keep its
	 * standalone no-NPU behaviour.
	 */
	if (!dev->of_node || !of_property_present(dev->of_node, "airoha,eth"))
		return ERR_PTR(-ENODEV);

	if (wfo_compat_npu)
		return wfo_compat_npu;

	npudev = airoha_npu_compat_device();
	if (!npudev)
		return ERR_PTR(-EPROBE_DEFER);

	base = ioremap(WFO_NPU_WINDOW_BASE, WFO_NPU_WINDOW_SIZE);
	if (!base)
		return ERR_PTR(-ENOMEM);

	regmap = regmap_init(npudev, NULL, base, &wfo_compat_regmap_config);
	if (IS_ERR(regmap)) {
		iounmap(base);
		return ERR_CAST(regmap);
	}

	npu = kzalloc(sizeof(*npu), GFP_KERNEL);
	if (!npu) {
		regmap_exit(regmap);
		iounmap(base);
		return ERR_PTR(-ENOMEM);
	}

	npu->dev = npudev;
	npu->regmap = regmap;
	npu->version = 1111;

	for (i = 0; i < ARRAY_SIZE(npu->irqs); i++) {
		int irq = of_irq_get(npudev->of_node,
				     NPU_NUM_CORES + 1 + i);

		if (irq < 0) {
			kfree(npu);
			regmap_exit(regmap);
			iounmap(base);
			return ERR_PTR(irq);
		}
		npu->irqs[i] = irq;
	}

	npu->ops.wlan_init_reserved_memory = wfo_compat_wlan_init_memory;
	npu->ops.wlan_send_msg = wfo_compat_wlan_send_msg;
	npu->ops.wlan_get_msg = wfo_compat_wlan_get_msg;
	npu->ops.wlan_get_queue_addr = wfo_compat_get_queue_addr;
	npu->ops.wlan_set_irq_status = wfo_compat_set_irq_status;
	npu->ops.wlan_get_irq_status = wfo_compat_get_irq_status;
	npu->ops.wlan_enable_irq = wfo_compat_enable_irq;
	npu->ops.wlan_disable_irq = wfo_compat_disable_irq;

	dma_set_mask_and_coherent(npudev, DMA_BIT_MASK(32));
	err = of_reserved_mem_device_init_by_name(npudev, npudev->of_node,
						  "dma");
	if (err)
		dev_warn(npudev, "wfo compat: no dma reserved pool: %d\n", err);

	wfo_compat_npu = npu;
	dev_info(npudev, "wfo compat npu backend ready (irqs %d..%d)\n",
		 npu->irqs[0], npu->irqs[ARRAY_SIZE(npu->irqs) - 1]);
	return npu;
}

static bool wfo_compat_put(struct airoha_npu *npu)
{
	return npu == wfo_compat_npu;
}

static const struct airoha_npu_compat_ops wfo_compat_ops = {
	.get = wfo_compat_get,
	.put = wfo_compat_put,
};

int airoha_npu_wfo_compat_register(void)
{
	airoha_npu_register_compat(&wfo_compat_ops);
	return 0;
}

void airoha_npu_wfo_compat_unregister(void)
{
	airoha_npu_unregister_compat(&wfo_compat_ops);
}
