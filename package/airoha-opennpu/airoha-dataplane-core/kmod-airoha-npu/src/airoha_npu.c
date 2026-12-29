// SPDX-License-Identifier: GPL-2.0-only
/*
 * Airoha OpenNPU host driver (AN7581 / AN7583 / AN7552).
 *
 * Clean-room implementation based on the shared hardware contract in
 * airoha-soc-specs/include (airoha_soc_map.h, airoha_npu_mbox.h,
 * airoha_hw_extra.h) and the public mainline airoha_npu.c register facts.
 * It owns:
 *   - firmware load of npu_rv32.bin / npu_data.bin via request_firmware_direct
 *   - Hart 0 cold boot and slave Hart wake through the cluster boot registers
 *   - a 256-byte aligned coherent DMA mailbox slot pool (static slots)
 *   - MBQ0..7 host->NPU kicks and MBQ8 NPU->host notification servicing
 *   - per-hart watchdog (shared heartbeat array + CR_NPU_MIB19)
 *   - single-hart hot restart and NOWIFI idle clock gating
 *   - Generic Netlink family "airoha_npu"
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/interrupt.h>
#include <linux/bitmap.h>
#include <linux/slab.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/netdevice.h>
#include <linux/ethtool.h>
#include <net/rtnetlink.h>
#include <net/net_namespace.h>
#include <linux/genetlink.h>
#include <net/genetlink.h>

#include "airoha_soc_map.h"
#include "airoha_hw_extra.h"
#include "airoha_npu_mbox.h"
#include "airoha_qdma_hw.h"
#include "airoha_foe_hw.h"
#include "airoha_ppe_hw_extra.h"
#include "airoha_ppe_export.h"
#include "airoha_bosa_hw.h"
#include "airoha_soc_bus_export.h"
#include "airoha_netlink_uapi.h"
#include "airoha_npu_export.h"

#define NPU_SLOT_SIZE		256U
#define NPU_SLOT_COUNT		256U
#define NPU_NOTIFY_SLOTS	8U	/* pool slots 0..7: MBQ8 notification mailbox */
#define NPU_MBOX_TIMEOUT_US	200000U
#define NPU_BOOT_TIMEOUT_US	2000000U
#define NPU_DEFAULT_MISS_LIMIT	5U
#define NPU_SHMEM_OFF_WIFI_PROFILE	0x7cU
#define NPU_SHMEM_OFF_BUSY_PCT_X10	0x380U
#define NPU_SHMEM_OFF_CPU_MHZ		0x3e0U
#define NPU_SHMEM_OFF_SRAM_TOTAL_KB	0x3e4U
#define NPU_SHMEM_OFF_L2C_SRAM_KB	0x3e8U
#define NPU_SHMEM_OFF_HW_CAPS		0x3ecU
#define NPU_SHMEM_OFF_STD_MBOX_RX	0x3f0U
#define NPU_SHMEM_OFF_PPE_COMPAT_CMDS	0x3f4U
#define NPU_SHMEM_OFF_WFO_COMPAT_VER	0x3f8U
#define NPU_SHMEM_OFF_WFO_CTRL		0x3e80U
#define NPU_WFO_MT7996_TELEM_MAGIC	0x57464F33U

#define NPU_HWCAP_L2C_SRAM		BIT(0)
#define NPU_HWCAP_GDMA			BIT(1)
#define NPU_HWCAP_HW_MUTEX_V2		BIT(2)
#define NPU_HWCAP_DUAL_ABI		BIT(3)
#define NPU_HWCAP_PPE_COMPAT		BIT(4)
#define NPU_HWCAP_MT7996_WFO		BIT(5)
#define NPU_HWCAP_SCHED_POOL		BIT(6)
#define NPU_HWCAP_TCN_Q16		BIT(7)

/* Local host->NPU mailbox opcodes understood by the future NPU firmware. */
#define NPU_OP_SET_ROLE		0x0001U

struct npu_soc_info {
	unsigned int active_harts;
	unsigned int l2_size;
};

static const struct npu_soc_info npu_info_7581 = { 8, AIROHA_NPU_L2_SRAM_SIZE_7581 };
static const struct npu_soc_info npu_info_7583 = { 6, AIROHA_NPU_L2_SRAM_SIZE_7583 };
static const struct npu_soc_info npu_info_7552 = { 2, AIROHA_NPU_L2_SRAM_SIZE_7552 };

struct npu_hart {
	u8 online;
	u8 clock_on;
	u8 role;
	u32 heartbeat;
	u32 last_hb;
	u32 busy_pct_x10;
	u32 stall;
	u32 faults;
	u32 restarts;
};

struct airoha_npu {
	struct device *dev;
	struct npu_soc_info info;

	void __iomem *l2;		/* NPU L2 instruction SRAM */
	void __iomem *fw_area;		/* reserved DDR firmware window */
	void __iomem *shared;		/* 64K shared data SRAM (heartbeats) */
	void __iomem *cluster;		/* 0x1ec06000 boot controller */
	void __iomem *mbox;		/* 0x1ec0c000 MBQ/MIB */
	void __iomem *chip_scu;		/* 0x1fa20000 clock gates */

	struct airoha_npu_mbox_slot *slots;
	dma_addr_t slots_dma;
	DECLARE_BITMAP(slot_used, NPU_SLOT_COUNT);
	spinlock_t slot_lock;

	phys_addr_t fw_phys;
	resource_size_t fw_size;
	resource_size_t fw_map_len;
	struct mutex lock;		/* serializes netlink state changes */
	struct mutex mbox_lock[AIROHA_NPU_MAX_HARTS]; /* serializes MBQ per hart */
	struct delayed_work wdt_work;
	int irq;

	u32 kick_seq[AIROHA_NPU_MAX_HARTS];
	u32 last_notif_core;
	u32 last_notif_len;
	u32 last_notif_opcode;
	u32 last_notif_seq;
	u32 mbox_kicks;
	u32 mbox_notifications;
	u64 mbox_timeouts;
	u32 ready_magic;
	u32 fw_bytes;
	u32 wifi_profile;
	u32 chip_family;
	u32 chip_revision;
	u32 wdt_miss_limit;
	unsigned int powered_mask;
	bool clocks_gated;
	struct npu_hart harts[AIROHA_NPU_MAX_HARTS];

	struct proc_dir_entry *proc_dir;
	struct mutex tcn_io_lock;
	struct airoha_npu_sched_ping_rsp sched_last_ping;
	bool sched_ping_ran;
	u32 sched_ping_seq;
	struct airoha_npu_tcn_selftest_rsp tcn_last_selftest;
	bool tcn_selftest_ran;
	char tcn_last_json[4096];
	size_t tcn_last_json_len;
};

static struct airoha_npu *g_npu;
static DEFINE_MUTEX(npu_family_lock);
static bool soc_family_registered;

static char *rv32_firmware = "airoha/npu_rv32.bin";
module_param(rv32_firmware, charp, 0444);
MODULE_PARM_DESC(rv32_firmware, "OpenNPU RV32 firmware image (request_firmware_direct)");

static char *data_firmware = "airoha/npu_data.bin";
module_param(data_firmware, charp, 0444);
MODULE_PARM_DESC(data_firmware, "OpenNPU shared-SRAM data image (request_firmware_direct)");

static unsigned int active_harts = 0;
module_param(active_harts, uint, 0444);
MODULE_PARM_DESC(active_harts, "Override active hart count (0 = derive from SoC compatible)");

static bool nowifi = true;
module_param(nowifi, bool, 0444);
MODULE_PARM_DESC(nowifi, "Allow NOWIFI idle clock gating when every hart is powered off");

/* r24 debug knob: PA published to the FW in MIB16 for the WFO main ring
 * region.  0xffffffff (default) resolves the DTS "wfo-main" region;
 * 0 forces the legacy in-SRAM placement (r22 behaviour) for A/B testing. */
static uint wfo_main_pa_override = 0xffffffffU;
module_param(wfo_main_pa_override, uint, 0444);
MODULE_PARM_DESC(wfo_main_pa_override, "WFO main ring PA for MIB16 (0 = legacy SRAM, 0xffffffff = DTS)");

/* ---------------------------------------------------------------------- */
/* Coherent mailbox slot pool                                             */
/* ---------------------------------------------------------------------- */

static int npu_slot_alloc(struct airoha_npu *np)
{
	unsigned long flags;
	int idx;

	spin_lock_irqsave(&np->slot_lock, flags);
	idx = find_next_zero_bit(np->slot_used, NPU_SLOT_COUNT, NPU_NOTIFY_SLOTS);
	if (idx >= NPU_SLOT_COUNT) {
		spin_unlock_irqrestore(&np->slot_lock, flags);
		return -ENOSPC;
	}
	set_bit(idx, np->slot_used);
	spin_unlock_irqrestore(&np->slot_lock, flags);
	return idx;
}

static void npu_slot_free(struct airoha_npu *np, int idx)
{
	unsigned long flags;

	if (idx < 0 || idx >= NPU_SLOT_COUNT)
		return;
	spin_lock_irqsave(&np->slot_lock, flags);
	clear_bit(idx, np->slot_used);
	spin_unlock_irqrestore(&np->slot_lock, flags);
}

/*
 * Synchronous host->NPU mailbox request using a preallocated coherent
 * 256-byte aligned slot.  Never maps the kernel stack and never sleeps
 * inside the DMA slot.  The slot address is written to MBQ_CTRL0(hart),
 * the arg word to MBQ_CTRL3, and MBQ_CTRL2 is incremented last so the
 * hardware kick only fires after the payload and arg are visible.
 */
static int npu_mbox_send_rx(struct airoha_npu *np, unsigned int hart,
			    u8 func_id, u32 opcode,
			    const void *tx_payload, u32 tx_len,
			    void *rx_payload, u32 rx_cap, u32 *rx_len,
			    u32 *ret_status)
{
	struct airoha_npu_mbox_slot *slot;
	union airoha_npu_mbox_arg arg = { .raw = 0 };
	dma_addr_t addr;
	unsigned long flags;
	u32 seq, val;
	int idx, ret;

	if (!np || hart >= np->info.active_harts)
		return -EINVAL;
	if (tx_len > sizeof(slot->payload))
		return -EMSGSIZE;

	mutex_lock(&np->mbox_lock[hart]);

	idx = npu_slot_alloc(np);
	if (idx < 0) {
		mutex_unlock(&np->mbox_lock[hart]);
		return -ENOSPC;
	}

	spin_lock_irqsave(&np->slot_lock, flags);
	slot = &np->slots[idx];
	memset(slot, 0, sizeof(*slot));
	slot->cmd_opcode = opcode;
	seq = ++np->kick_seq[hart];
	slot->seq_cookie = seq;
	slot->payload_bytes = tx_len;
	if (tx_payload && tx_len)
		memcpy(slot->payload, tx_payload, tx_len);
	addr = np->slots_dma + (dma_addr_t)idx * NPU_SLOT_SIZE;
	np->mbox_kicks++;
	spin_unlock_irqrestore(&np->slot_lock, flags);

	arg.bits.func_id = func_id;
	arg.bits.static_buff = 1;
	arg.bits.block_mode = 1;

	/* coherent memory -> device ordering before the doorbell */
	dma_wmb();
	iowrite32(lower_32_bits(addr), np->mbox + AIROHA_NPU_MBQ_CTRL0(hart));
	iowrite32(tx_len, np->mbox + AIROHA_NPU_MBQ_CTRL1(hart));
	iowrite32(arg.raw, np->mbox + AIROHA_NPU_MBQ_CTRL3(hart));
	wmb();
	iowrite32(seq, np->mbox + AIROHA_NPU_MBQ_CTRL2(hart));

	ret = readl_poll_timeout(np->mbox + AIROHA_NPU_MBQ_CTRL3(hart), val,
				 val & (1U << 1), 25, NPU_MBOX_TIMEOUT_US);
	if (ret) {
		spin_lock_irqsave(&np->slot_lock, flags);
		np->mbox_timeouts++;
		memset(slot, 0, sizeof(*slot));
		dma_wmb();
		spin_unlock_irqrestore(&np->slot_lock, flags);
		dev_warn_ratelimited(np->dev,
				     "hart %u mailbox timeout (func %u op %#x)\n",
				     hart, func_id, opcode);
	} else {
		dma_rmb();
		if (slot->seq_cookie != seq) {
			dev_warn_ratelimited(np->dev,
					     "hart %u mailbox cookie mismatch (%u != %u)\n",
					     hart, slot->seq_cookie, seq);
			ret = -EPROTO;
		} else {
			u32 resp_len = slot->payload_bytes;

			if (rx_len)
				*rx_len = resp_len;
			if (rx_payload && rx_cap) {
				u32 copy_len = min_t(u32, resp_len,
						     (u32)sizeof(slot->payload));

				copy_len = min_t(u32, copy_len, rx_cap);
				if (copy_len)
					memcpy(rx_payload, slot->payload,
					       copy_len);
			}
			if (ret_status)
				*ret_status = (val >> 2) & 0x7U;
		}
	}
	if (!ret)
		npu_slot_free(np, idx);
	/* Timed-out slots stay reserved so the NPU cannot DMA into a reused slot. */
	mutex_unlock(&np->mbox_lock[hart]);
	return ret ? (ret == -EPROTO ? -EPROTO : -ETIMEDOUT) : 0;
}

static int npu_mbox_send(struct airoha_npu *np, unsigned int hart, u8 func_id,
			 u32 opcode, const void *payload, u32 len,
			 u32 *ret_status)
{
	return npu_mbox_send_rx(np, hart, func_id, opcode, payload, len,
				NULL, 0, NULL, ret_status);
}

int airoha_npu_mbox_rpc(unsigned int hart, u8 func_id, u32 opcode,
			const void *tx_payload, u32 tx_len,
			void *rx_payload, u32 rx_cap, u32 *rx_len,
			u32 *ret_status)
{
	struct airoha_npu *np = READ_ONCE(g_npu);

	if (!np || hart >= np->info.active_harts)
		return -ENODEV;
	if (!np->harts[hart].online || !np->harts[hart].clock_on)
		return -ENODEV;
	return npu_mbox_send_rx(np, hart, func_id, opcode, tx_payload, tx_len,
				rx_payload, rx_cap, rx_len, ret_status);
}
EXPORT_SYMBOL_GPL(airoha_npu_mbox_rpc);

int airoha_npu_find_hart_by_role(u32 role)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	unsigned int h;

	if (!np)
		return -ENODEV;
	for (h = 0; h < np->info.active_harts; h++) {
		if (np->harts[h].online && np->harts[h].clock_on &&
		    np->harts[h].role == role)
			return (int)h;
	}
	return -ENODEV;
}
EXPORT_SYMBOL_GPL(airoha_npu_find_hart_by_role);

/* Device pointer of the clean-room NPU (for the mainline API compat shim). */
struct device *airoha_npu_compat_device(void)
{
	struct airoha_npu *np = READ_ONCE(g_npu);

	return np ? np->dev : NULL;
}
EXPORT_SYMBOL_GPL(airoha_npu_compat_device);

/* ---------------------------------------------------------------------- */
/* Mainline WLAN mailbox compatibility path (NPU_FUNC_WIFI = 0)            */
/*                                                                         */
/* mt76's NPU/WED init and the clean-room WFO firmware use the upstream   */
/* airoha_npu WLAN message format: 8-byte header (ifindex:4, func_type:4, */
/* func_id) followed by up to 248 data bytes.  The mailbox argument uses  */
/* the mainline layout (block_mode=1, static_buff=0, func_id=0) and the   */
/* NPU replies in place in the same coherent buffer (DONE bit in CTRL3).  */
/* ---------------------------------------------------------------------- */

int airoha_npu_wlan_mbox_compat(unsigned int ifindex, unsigned int func_type,
				unsigned int func_id,
				const void *data, unsigned int data_len,
				void *reply, unsigned int reply_cap,
				unsigned int *ret_status)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	struct airoha_npu_mbox_slot *slot;
	union airoha_npu_mbox_arg arg = { .raw = 0 };
	dma_addr_t addr;
	unsigned long flags;
	unsigned int len, seq, val;
	int idx, ret;

	if (!np)
		return -ENODEV;
	if (ifindex > 15 || func_type > 15 || data_len > 240)
		return -EINVAL;

	len = 8U + data_len;

	mutex_lock(&np->mbox_lock[0]);

	idx = npu_slot_alloc(np);
	if (idx < 0) {
		mutex_unlock(&np->mbox_lock[0]);
		return -ENOSPC;
	}

	spin_lock_irqsave(&np->slot_lock, flags);
	slot = &np->slots[idx];
	memset(slot, 0, NPU_SLOT_SIZE);
	((u32 *)slot)[0] = (ifindex & 0xFU) | ((func_type & 0xFU) << 4);
	((u32 *)slot)[1] = func_id;
	if (data && data_len)
		memcpy((u8 *)slot + 8, data, data_len);
	seq = ++np->kick_seq[0];
	addr = np->slots_dma + (dma_addr_t)idx * NPU_SLOT_SIZE;
	np->mbox_kicks++;
	spin_unlock_irqrestore(&np->slot_lock, flags);

	arg.bits.block_mode = 1;
	arg.bits.static_buff = 0;	/* mainline message layout */
	arg.bits.func_id = 0;		/* NPU_FUNC_WIFI */

	/* coherent memory -> device ordering before the doorbell */
	dma_wmb();
	iowrite32(lower_32_bits(addr), np->mbox + AIROHA_NPU_MBQ_CTRL0(0));
	iowrite32(len, np->mbox + AIROHA_NPU_MBQ_CTRL1(0));
	iowrite32(arg.raw, np->mbox + AIROHA_NPU_MBQ_CTRL3(0));
	wmb();
	iowrite32(seq, np->mbox + AIROHA_NPU_MBQ_CTRL2(0));

	ret = readl_poll_timeout(np->mbox + AIROHA_NPU_MBQ_CTRL3(0), val,
				 val & (1U << 1), 25, NPU_MBOX_TIMEOUT_US);
	if (ret) {
		spin_lock_irqsave(&np->slot_lock, flags);
		np->mbox_timeouts++;
		memset(slot, 0, NPU_SLOT_SIZE);
		dma_wmb();
		spin_unlock_irqrestore(&np->slot_lock, flags);
		dev_warn_ratelimited(np->dev,
				     "wlan mbox timeout (ifindex %u func %u/%u)\n",
				     ifindex, func_type, func_id);
		ret = -ETIMEDOUT;
	} else {
		dma_rmb();
		if (ret_status)
			*ret_status = (val >> 2) & 0x7U;
		if (reply && reply_cap) {
			unsigned int copy = min_t(unsigned int, reply_cap, 240U);

			memcpy(reply, (u8 *)slot + 8, copy);
		}
		ret = ((val >> 2) & 0x7U) == 1U ? 0 : -EREMOTEIO;
	}
	if (!ret)
		npu_slot_free(np, idx);
	/* Timed-out slots stay reserved so the NPU cannot DMA into a reused slot. */
	mutex_unlock(&np->mbox_lock[0]);
	return ret;
}
EXPORT_SYMBOL_GPL(airoha_npu_wlan_mbox_compat);

/* ---------------------------------------------------------------------- */
/* /proc/airoha_npu/wlan_mbox: smoke-test the mainline WLAN mailbox path   */
/*   write: "<ifindex> <func_type> <func_id> [hex data]"                   */
/*   read : result of the last request                                     */
/* ---------------------------------------------------------------------- */

static DEFINE_MUTEX(npu_wlan_mbox_lock);
static char npu_wlan_mbox_last[640] = "no request yet\n";

static int npu_wlan_mbox_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%s", npu_wlan_mbox_last);
	return 0;
}

static int npu_wlan_mbox_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, npu_wlan_mbox_proc_show, pde_data(inode));
}

static ssize_t npu_wlan_mbox_proc_write(struct file *file,
					const char __user *ubuf,
					size_t count, loff_t *ppos)
{
	char kbuf[600], hex[481], out[600];
	unsigned int ifindex, ftype, fid;
	unsigned int status = 0;
	u8 data[240], reply[240];
	unsigned int dlen = 0, i, j;
	int ret;

	if (count == 0 || count >= sizeof(kbuf) - 1)
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	hex[0] = '\0';
	if (sscanf(kbuf, "%u %u %u %480s", &ifindex, &ftype, &fid, hex) < 3)
		return -EINVAL;

	if (strlen(hex) > 0) {
		size_t hl = strlen(hex);

		if (hl & 1)
			return -EINVAL;
		for (i = 0; i < hl / 2; i++) {
			if (i >= sizeof(data))
				return -EINVAL;
			if (sscanf(hex + i * 2, "%2hhx", &data[i]) != 1)
				return -EINVAL;
		}
		dlen = (unsigned int)(hl / 2);
	}

	memset(reply, 0, sizeof(reply));
	ret = airoha_npu_wlan_mbox_compat(ifindex, ftype, fid, data, dlen,
					  reply, sizeof(reply), &status);

	j = scnprintf(out, sizeof(out),
		      "ifindex=%u func_type=%u func_id=%u datalen=%u -> ret=%d status=%u reply=",
		      ifindex, ftype, fid, dlen, ret, status);
	if (!ret) {
		for (i = 0; i < 32 && j + 3 < sizeof(out); i++)
			j += scnprintf(out + j, sizeof(out) - j, "%02x", reply[i]);
	}
	if (j + 1 < sizeof(out))
		out[j++] = '\n';
	out[j] = '\0';

	mutex_lock(&npu_wlan_mbox_lock);
	strscpy(npu_wlan_mbox_last, out, sizeof(npu_wlan_mbox_last));
	mutex_unlock(&npu_wlan_mbox_lock);

	return ret ? ret : (ssize_t)count;
}

static const struct proc_ops npu_wlan_mbox_proc_ops = {
	.proc_open    = npu_wlan_mbox_proc_open,
	.proc_read    = seq_read,
	.proc_write   = npu_wlan_mbox_proc_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* ---------------------------------------------------------------------- */
/* Hart lifecycle                                                         */
/* ---------------------------------------------------------------------- */

static void npu_hart_restart_locked(struct airoha_npu *np, unsigned int h)
{
	u32 cfg;

	if (h >= np->info.active_harts)
		return;
	/* Single-hart reboot: reboot mask bit 8+h, trigger 0x2 */
	cfg = ioread32(np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
	cfg = (cfg & 0xFFU) | (0x100U << h);
	iowrite32(cfg, np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
	wmb();
	iowrite32(0x2U, np->cluster + AIROHA_NPU_BOOT_TRIGGER_REG);
}

static void npu_boot_hart0_locked(struct airoha_npu *np)
{
	u32 val;
	int ret;
	unsigned int h;

	for (h = 0; h < np->info.active_harts; h++) {
		/* Boot each hart from the resolved reserved DDR firmware window. */
		iowrite32(lower_32_bits(np->fw_phys),
			  np->cluster + AIROHA_NPU_BOOT_BASE_REG(h));
	}
	usleep_range(1000, 2000);

	/* NPU_V2/AN7581 starts all harts with the full enable mask.  The
	 * per-hart trigger-2 path only wakes hart 1 reliably on this stepping;
	 * secondary harts 2..7 remain parked at the firmware barrier. */
	iowrite32(0x00ffU, np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
	wmb();
	iowrite32(0x0001U, np->cluster + AIROHA_NPU_BOOT_TRIGGER_REG);

	ret = readl_poll_timeout(np->mbox + AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_READY_MAGIC),
				 val, val == AIROHA_NPU_READY_MAGIC,
				 1000, NPU_BOOT_TIMEOUT_US);
	np->ready_magic = ioread32(np->mbox +
				   AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_READY_MAGIC));
	np->harts[0].online = ret == 0;
	np->harts[0].clock_on = 1;
	np->powered_mask |= BIT(0);
	if (ret)
		dev_err(np->dev, "Hart 0 did not report ready magic (%#x)\n",
			np->ready_magic);
	else
		dev_info(np->dev, "Hart 0 ready (magic %#x)\n", np->ready_magic);

	/* Published by the firmware in npu_shared.wifi_profile at ready time. */
	np->wifi_profile = ioread32(np->shared + NPU_SHMEM_OFF_WIFI_PROFILE);
	np->chip_family = ioread32(np->shared + 0x20);
	np->chip_revision = ioread32(np->shared + 0x24);
}

static void npu_wake_slaves_locked(struct airoha_npu *np)
{
	unsigned int h;

	/* All harts were released by the 0xff BOOT_CONFIG/trigger-1 start.
	 * The firmware's boot.S barrier keeps them parked until hart 0 has
	 * cleared BSS, so only the host bookkeeping remains here.
	 */
	for (h = 1; h < np->info.active_harts; h++) {
		np->harts[h].online = 1;
		np->harts[h].clock_on = 1;
		np->powered_mask |= BIT(h);
	}
}

static void npu_clock_gate(struct airoha_npu *np, bool gate)
{
	u32 val;

	if (gate == np->clocks_gated)
		return;

	if (gate) {
		/*
		 * Power-down order: gate NPU cluster SRAM banks first while
		 * the cluster bus clock is still running, then gate chip-SCU
		 * clocks. Reading/writing cluster MMIO after clearing chip-SCU
		 * clocks stalls the AXI/PBUS bridge on AN7581.
		 */
		val = ioread32(np->cluster + AIROHA_NPU_CLUSTER_SRAM_GATE0);
		val |= AIROHA_NPU_CLUSTER_SRAM_MASK0;
		iowrite32(val, np->cluster + AIROHA_NPU_CLUSTER_SRAM_GATE0);

		val = ioread32(np->cluster + AIROHA_NPU_CLUSTER_SRAM_GATE1);
		val |= AIROHA_NPU_CLUSTER_SRAM_MASK1;
		iowrite32(val, np->cluster + AIROHA_NPU_CLUSTER_SRAM_GATE1);
		wmb();
		udelay(10);

		/* Verified chip-SCU NPU clock gates (airoha_hw_extra.h): clear to gate. */
		val = ioread32(np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE0);
		val &= ~AIROHA_CHIP_SCU_NPU_CLK_BIT0;
		iowrite32(val, np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE0);

		val = ioread32(np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE1);
		val &= ~AIROHA_CHIP_SCU_NPU_CLK_BIT1;
		iowrite32(val, np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE1);

		val = ioread32(np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE2);
		val &= ~AIROHA_CHIP_SCU_NPU_CLK_BITS2;
		iowrite32(val, np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE2);
		wmb();
	} else {
		/*
		 * Power-up order: enable chip-SCU NPU clocks first and wait
		 * for the bus clock to settle before clearing cluster SRAM
		 * power-save masks.
		 */
		val = ioread32(np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE0);
		val |= AIROHA_CHIP_SCU_NPU_CLK_BIT0;
		iowrite32(val, np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE0);

		val = ioread32(np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE1);
		val |= AIROHA_CHIP_SCU_NPU_CLK_BIT1;
		iowrite32(val, np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE1);

		val = ioread32(np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE2);
		val |= AIROHA_CHIP_SCU_NPU_CLK_BITS2;
		iowrite32(val, np->chip_scu + AIROHA_CHIP_SCU_NPU_CLK_GATE2);
		wmb();
		udelay(10);

		val = ioread32(np->cluster + AIROHA_NPU_CLUSTER_SRAM_GATE0);
		val &= ~AIROHA_NPU_CLUSTER_SRAM_MASK0;
		iowrite32(val, np->cluster + AIROHA_NPU_CLUSTER_SRAM_GATE0);

		val = ioread32(np->cluster + AIROHA_NPU_CLUSTER_SRAM_GATE1);
		val &= ~AIROHA_NPU_CLUSTER_SRAM_MASK1;
		iowrite32(val, np->cluster + AIROHA_NPU_CLUSTER_SRAM_GATE1);
		wmb();
	}

	np->clocks_gated = gate;
}

/* Returns 0 or a negative errno.  Called with np->lock held. */
static int npu_set_power_locked(struct airoha_npu *np, unsigned int h, bool on)
{
	u32 cfg, val;
	int ret = 0;

	if (h >= np->info.active_harts)
		return -EINVAL;

	if (on) {
		npu_clock_gate(np, false);
		cfg = ioread32(np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
		if (h == 0 && !np->harts[0].online) {
			iowrite32(cfg | BIT(0),
				  np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
			wmb();
			iowrite32(0x1U, np->cluster + AIROHA_NPU_BOOT_TRIGGER_REG);
			ret = readl_poll_timeout(np->mbox +
						 AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_READY_MAGIC),
						 val, val == AIROHA_NPU_READY_MAGIC,
						 1000, NPU_BOOT_TIMEOUT_US);
			np->ready_magic = ioread32(np->mbox +
				AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_READY_MAGIC));
			if (ret)
				return -ETIMEDOUT;
			np->harts[0].online = 1;
		} else {
			cfg = (cfg & 0xFFU) | BIT(h) | (0x100U << h);
			iowrite32(cfg, np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
			wmb();
			iowrite32(0x2U, np->cluster + AIROHA_NPU_BOOT_TRIGGER_REG);
			np->harts[h].online = 1;
		}
		np->harts[h].clock_on = 1;
		np->harts[h].stall = 0;
		np->powered_mask |= BIT(h);
	} else {
		if (h == 0 && (np->powered_mask & ~BIT(0)))
			return -EBUSY;
		cfg = ioread32(np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
		cfg &= ~(BIT(h) | (0x100U << h));
		iowrite32(cfg, np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
		wmb();
		iowrite32(0x2U, np->cluster + AIROHA_NPU_BOOT_TRIGGER_REG);
		np->harts[h].online = 0;
		np->harts[h].clock_on = 0;
		np->powered_mask &= ~BIT(h);
		if (nowifi && np->powered_mask == 0)
			npu_clock_gate(np, true);
	}
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Watchdog                                                               */
/* ---------------------------------------------------------------------- */

static void npu_wdt_work(struct work_struct *work)
{
	struct airoha_npu *np = container_of(to_delayed_work(work),
					     struct airoha_npu, wdt_work);
	unsigned int h;
	u32 hung, handled = 0;

	for (h = 0; h < np->info.active_harts; h++) {
		struct npu_hart *hart = &np->harts[h];
		u32 hb, bp;

		if (!hart->online || !hart->clock_on) {
			hart->busy_pct_x10 = 0;
			continue;
		}
		hb = ioread32(np->shared + (h << 2));
		hart->heartbeat = hb;
		bp = ioread32(np->shared + NPU_SHMEM_OFF_BUSY_PCT_X10 + (h << 2));
		hart->busy_pct_x10 = min_t(u32, bp, 1000U);
		if (hb != hart->last_hb) {
			hart->last_hb = hb;
			hart->stall = 0;
			continue;
		}
		if (++hart->stall < np->wdt_miss_limit)
			continue;

		dev_warn(np->dev, "hart %u heartbeat stalled for %u s, restarting\n",
			 h, hart->stall);
		hart->faults++;
		hart->restarts++;
		hart->stall = 0;
		mutex_lock(&np->lock);
		npu_hart_restart_locked(np, h);
		mutex_unlock(&np->lock);
	}

	/* CR_NPU_MIB19 hung-core bitmap reported by the NPU itself. */
	hung = ioread32(np->mbox + AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_HUNG_CORE_MASK));
	hung &= GENMASK(np->info.active_harts - 1, 0);
	if (hung) {
		mutex_lock(&np->lock);
		for (h = 0; h < np->info.active_harts; h++) {
			if (!(hung & BIT(h)))
				continue;
			if (!np->harts[h].clock_on)
				continue;
			handled |= BIT(h);
			np->harts[h].faults++;
			np->harts[h].restarts++;
			np->harts[h].stall = 0;
			npu_hart_restart_locked(np, h);
		}
		/* acknowledge the handled hung bits */
		iowrite32(hung & ~handled,
			  np->mbox + AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_HUNG_CORE_MASK));
		mutex_unlock(&np->lock);
	}

	schedule_delayed_work(&np->wdt_work, HZ);
}

static irqreturn_t npu_mbox_irq(int irq, void *data)
{
	struct airoha_npu *np = data;
	u32 sts = ioread32(np->mbox + AIROHA_NPU_MBOX_INTR_STS);

	if (!(sts & (1U << 8)))
		return IRQ_NONE;

	/* W1C the NPU->host bit */
	iowrite32(BIT(8), np->mbox + AIROHA_NPU_MBOX_INTR_STS);

	{
		u32 core = ioread32(np->mbox + AIROHA_NPU_MBQ_CTRL0(8));
		u32 len = ioread32(np->mbox + AIROHA_NPU_MBQ_CTRL1(8));
		u32 seq = ioread32(np->mbox + AIROHA_NPU_MBQ_CTRL2(8));
		u32 arg = ioread32(np->mbox + AIROHA_NPU_MBQ_CTRL3(8));
		unsigned long flags;

		if (core < AIROHA_NPU_MAX_HARTS) {
			struct airoha_npu_mbox_slot *slot =
				&np->slots[core & 0x7U];

			spin_lock_irqsave(&np->slot_lock, flags);
			np->last_notif_core = core;
			np->last_notif_len = len;
			np->last_notif_opcode = slot->cmd_opcode;
			np->last_notif_seq = seq;
			np->mbox_notifications++;
			spin_unlock_irqrestore(&np->slot_lock, flags);
		}

		/* Acknowledge to the NPU: done_bit = 1, keep status bits. */
		iowrite32(arg | (1U << 1),
			  np->mbox + AIROHA_NPU_MBQ_CTRL3(8));
	}
	return IRQ_HANDLED;
}

/* ---------------------------------------------------------------------- */
/* Generic Netlink "airoha_npu"                                            */
/* ---------------------------------------------------------------------- */

static const struct nla_policy npu_policy[AIROHA_NPU_A_MAX + 1] = {
	[AIROHA_NPU_A_HART] = { .type = NLA_U32 },
	[AIROHA_NPU_A_ROLE] = { .type = NLA_U32 },
	[AIROHA_NPU_A_ONLINE] = { .type = NLA_U8 },
	[AIROHA_NPU_A_CLOCK_ON] = { .type = NLA_U8 },
	[AIROHA_NPU_A_HEARTBEAT] = { .type = NLA_U32 },
	[AIROHA_NPU_A_FAULTS] = { .type = NLA_U32 },
	[AIROHA_NPU_A_APP_NAME] = { .type = NLA_NUL_STRING,
				    .len = AIROHA_NL_MAX_APP_NAME_LEN },
	[AIROHA_NPU_A_APP_STATE] = { .type = NLA_U32 },
	[AIROHA_NPU_A_MAILBOX_TIMEOUTS] = { .type = NLA_U64 },
	[AIROHA_NPU_A_READY_MAGIC] = { .type = NLA_U32 },
	[AIROHA_NPU_A_FIRMWARE_BYTES] = { .type = NLA_U32 },
	[AIROHA_NPU_A_WIFI_PROFILE] = { .type = NLA_U32 },
	[AIROHA_NPU_A_STAT_PROCESSED] = { .type = NLA_U64 },
	[AIROHA_NPU_A_STAT_SECONDARY] = { .type = NLA_U64 },
	[AIROHA_NPU_A_STAT_DROPS] = { .type = NLA_U64 },
	[AIROHA_NPU_A_STAT_AUX0] = { .type = NLA_U32 },
	[AIROHA_NPU_A_STAT_AUX1] = { .type = NLA_U32 },
	[AIROHA_NPU_A_STAT_AUX2] = { .type = NLA_U32 },
	[AIROHA_NPU_A_STAT_AUX3] = { .type = NLA_U32 },
	[AIROHA_NPU_A_STAT_AUX4] = { .type = NLA_U32 },
	[AIROHA_NPU_A_STAT_AUX5] = { .type = NLA_U32 },
	[AIROHA_NPU_A_BUSY_PCT_X10] = { .type = NLA_U32 },
};

static struct genl_family airoha_npu_genl_family;

static int npu_get_harts_dumpit(struct sk_buff *skb, struct netlink_callback *cb)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	unsigned int idx = cb->args[0];
	void *hdr;

	if (!np)
		return -ENODEV;

	for (; idx < np->info.active_harts; idx++) {
		struct npu_hart *h = &np->harts[idx];
		u32 hb = h->heartbeat;
		u32 bp = 0;

		if (h->online && h->clock_on) {
			hb = ioread32(np->shared + (idx << 2));
			bp = ioread32(np->shared + NPU_SHMEM_OFF_BUSY_PCT_X10 + (idx << 2));
			bp = min_t(u32, bp, 1000U);
		}

		hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
				  cb->nlh->nlmsg_seq, &airoha_npu_genl_family,
				  NLM_F_MULTI, AIROHA_NPU_CMD_GET_HARTS);
		if (!hdr)
			break;
		if (nla_put_u32(skb, AIROHA_NPU_A_HART, idx) ||
		    nla_put_u32(skb, AIROHA_NPU_A_ROLE, h->role) ||
		    nla_put_u8(skb, AIROHA_NPU_A_ONLINE, h->online) ||
		    nla_put_u8(skb, AIROHA_NPU_A_CLOCK_ON, h->clock_on) ||
		    nla_put_u32(skb, AIROHA_NPU_A_HEARTBEAT, hb) ||
		    nla_put_u32(skb, AIROHA_NPU_A_FAULTS, h->faults) ||
		    nla_put_u32(skb, AIROHA_NPU_A_BUSY_PCT_X10, bp)) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		genlmsg_end(skb, hdr);
	}
	cb->args[0] = idx;
	return skb->len;
}

static const struct {
	const char *name;
	u8 func_id;
	u8 role;
} npu_plugins[] = {
	{ "wfo_rx", AIROHA_MFUNC_WIFI, AIROHA_NPU_ROLE_WFO_RX },
	{ "wfo_tx", AIROHA_MFUNC_WIFI, AIROHA_NPU_ROLE_WFO_TX },
	{ "dba", AIROHA_MFUNC_DBA, AIROHA_NPU_ROLE_DBA },
	{ "tunnel", AIROHA_MFUNC_TUNNEL, AIROHA_NPU_ROLE_TUNNEL },
	{ "tunnel_decap", AIROHA_MFUNC_TUNNEL, AIROHA_NPU_ROLE_TUNNEL_DECAP },
	{ "m2u", AIROHA_MFUNC_M2U, AIROHA_NPU_ROLE_M2U },
	{ "sqm", AIROHA_MFUNC_SQM, AIROHA_NPU_ROLE_SQM },
	{ "sqm_dl", AIROHA_MFUNC_SQM, AIROHA_NPU_ROLE_SQM_DL },
	{ "dpi", AIROHA_MFUNC_DPI, AIROHA_NPU_ROLE_DPI },
	{ "tr471", AIROHA_MFUNC_TR471, AIROHA_NPU_ROLE_TR471 },
};

static int npu_get_plugins_dumpit(struct sk_buff *skb, struct netlink_callback *cb)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	unsigned int idx = cb->args[0];
	void *hdr;

	if (!np)
		return -ENODEV;

	for (; idx < ARRAY_SIZE(npu_plugins); idx++) {
		unsigned int h;
		u32 assigned = 0xffffffffU;
		u32 state = 0;

		for (h = 0; h < np->info.active_harts; h++) {
			if (np->harts[h].role == npu_plugins[idx].role) {
				assigned = h;
				state = np->harts[h].online ? 1 : 2;
				break;
			}
		}
		hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
				  cb->nlh->nlmsg_seq, &airoha_npu_genl_family,
				  NLM_F_MULTI, AIROHA_NPU_CMD_GET_PLUGINS);
		if (!hdr)
			break;
		if (nla_put_string(skb, AIROHA_NPU_A_APP_NAME,
				   npu_plugins[idx].name) ||
		    nla_put_u32(skb, AIROHA_NPU_A_APP_STATE, state) ||
		    nla_put_u32(skb, AIROHA_NPU_A_HART, assigned)) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		genlmsg_end(skb, hdr);
	}
	cb->args[0] = idx;
	return skb->len;
}

static int npu_reply_hart(struct genl_info *info, u32 hart, bool with_role,
			  u32 role)
{
	struct sk_buff *msg;
	void *hdr;

	/* ABI v1: success payloads carry family-specific attrs only. */
	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &airoha_npu_genl_family, 0, info->genlhdr->cmd);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}
	if (nla_put_u32(msg, AIROHA_NPU_A_HART, hart) ||
	    (with_role && nla_put_u32(msg, AIROHA_NPU_A_ROLE, role))) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int npu_set_role_doit(struct sk_buff *skb, struct genl_info *info)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	u32 hart, role, status = 0;
	int ret;

	if (!np)
		return -ENODEV;
	if (!info->attrs[AIROHA_NPU_A_HART] || !info->attrs[AIROHA_NPU_A_ROLE])
		return -EINVAL;
	hart = nla_get_u32(info->attrs[AIROHA_NPU_A_HART]);
	role = nla_get_u32(info->attrs[AIROHA_NPU_A_ROLE]);
	if (hart >= np->info.active_harts || role > AIROHA_NPU_ROLE_MAX)
		return -EINVAL;
	if (!np->wifi_profile &&
	    (role == AIROHA_NPU_ROLE_WFO_RX ||
	     role == AIROHA_NPU_ROLE_WFO_TX ||
	     role == AIROHA_NPU_ROLE_TR471))
		return -EOPNOTSUPP;

	mutex_lock(&np->lock);
	np->harts[hart].role = role;
	ret = 0;
	if (np->harts[hart].online) {
		u32 msg_role = role;

		ret = npu_mbox_send(np, hart, AIROHA_MFUNC_NOTIFY,
				    NPU_OP_SET_ROLE, &msg_role,
				    sizeof(msg_role), &status);
		/* -ETIMEDOUT is reported to the caller; the software role
		 * assignment itself remains applied.
		 */
	}
	if (!ret && role == AIROHA_NPU_ROLE_OFF && nowifi &&
	    np->powered_mask && hart != 0) {
		/* idle worker harts may be clock gated on explicit SET_POWER */
	}
	mutex_unlock(&np->lock);
	return ret ? ret : npu_reply_hart(info, hart, true, role);
}

static int npu_reset_hart_doit(struct sk_buff *skb, struct genl_info *info)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	u32 hart;

	if (!np)
		return -ENODEV;
	if (!info->attrs[AIROHA_NPU_A_HART])
		return -EINVAL;
	hart = nla_get_u32(info->attrs[AIROHA_NPU_A_HART]);
	if (hart >= np->info.active_harts)
		return -EINVAL;

	mutex_lock(&np->lock);
	np->harts[hart].restarts++;
	np->harts[hart].stall = 0;
	np->harts[hart].online = 1;
	npu_hart_restart_locked(np, hart);
	mutex_unlock(&np->lock);
	return npu_reply_hart(info, hart, false, 0);
}

static int npu_set_power_doit(struct sk_buff *skb, struct genl_info *info)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	u32 hart;
	bool on;
	int ret;

	if (!np)
		return -ENODEV;
	if (!info->attrs[AIROHA_NPU_A_HART])
		return -EINVAL;
	hart = nla_get_u32(info->attrs[AIROHA_NPU_A_HART]);
	if (info->attrs[AIROHA_NPU_A_CLOCK_ON])
		on = nla_get_u8(info->attrs[AIROHA_NPU_A_CLOCK_ON]) != 0;
	else if (info->attrs[AIROHA_NPU_A_ONLINE])
		on = nla_get_u8(info->attrs[AIROHA_NPU_A_ONLINE]) != 0;
	else
		return -EINVAL;

	mutex_lock(&np->lock);
	ret = npu_set_power_locked(np, hart, on);
	mutex_unlock(&np->lock);
	if (ret)
		return ret;
	return npu_reply_hart(info, hart, false, 0);
}

static int npu_get_mailbox_stats_doit(struct sk_buff *skb,
				      struct genl_info *info)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	struct sk_buff *msg;
	unsigned long flags;
	u64 timeouts;
	void *hdr;

	if (!np)
		return -ENODEV;
	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &airoha_npu_genl_family, 0,
			  AIROHA_NPU_CMD_GET_MAILBOX_STATS);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}
	spin_lock_irqsave(&np->slot_lock, flags);
	timeouts = np->mbox_timeouts;
	spin_unlock_irqrestore(&np->slot_lock, flags);
	if (nla_put_u64_64bit(msg, AIROHA_NPU_A_MAILBOX_TIMEOUTS, timeouts,
			      AIROHA_NPU_A_UNSPEC) ||
	    nla_put_u32(msg, AIROHA_NPU_A_READY_MAGIC, np->ready_magic) ||
	    nla_put_u32(msg, AIROHA_NPU_A_FIRMWARE_BYTES, np->fw_bytes) ||
	    nla_put_u32(msg, AIROHA_NPU_A_WIFI_PROFILE, np->wifi_profile)) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int npu_get_app_stats_dumpit(struct sk_buff *skb,
				    struct netlink_callback *cb)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	unsigned int idx = cb->args[0];

	if (!np)
		return -ENODEV;

	for (; idx < np->info.active_harts; idx++) {
		struct npu_hart *h = &np->harts[idx];
		const char *app_name = NULL;
		u64 processed = 0, secondary = 0, drops = 0;
		u32 aux[6] = { 0 };
		u32 rx_len = 0, ret_status = 0, role, state;
		void *hdr;
		int rc = -ENODEV;

		if (!h->online || !h->clock_on)
			continue;

		role = h->role;
		switch (role) {
		case AIROHA_NPU_ROLE_DPI: {
			struct airoha_npu_dpi_stats st;

			memset(&st, 0, sizeof(st));
			app_name = "dpi";
			rc = npu_mbox_send_rx(np, idx, AIROHA_MFUNC_DPI,
					      AIROHA_NPU_DPI_CMD_GET_STATS,
					      NULL, 0, &st, sizeof(st),
					      &rx_len, &ret_status);
			if (rc == 0 && ret_status == 1 && rx_len >= sizeof(st)) {
				processed = st.pkts_classified;
				secondary = st.rule_matches;
				drops = st.parse_errors;
				aux[0] = st.tls_sni_hits;
				aux[1] = st.http_host_hits;
				aux[2] = st.p2p_bt_hits;
				aux[3] = st.active_rules;
				aux[4] = st.audit_events_in;
				aux[5] = st.audit_buckets_active;
			}
			break;
		}
		case AIROHA_NPU_ROLE_SQM:
		case AIROHA_NPU_ROLE_SQM_DL: {
			struct airoha_npu_sqm_stats st;

			memset(&st, 0, sizeof(st));
			app_name = (role == AIROHA_NPU_ROLE_SQM_DL) ?
				   "sqm_dl" : "sqm_ul";
			rc = npu_mbox_send_rx(np, idx, AIROHA_MFUNC_SQM,
					      AIROHA_NPU_SQM_CMD_GET_STATS,
					      NULL, 0, &st, sizeof(st),
					      &rx_len, &ret_status);
			if (rc == 0 && ret_status == 1 && rx_len >= sizeof(st)) {
				processed = st.enqueued;
				secondary = st.emitted;
				drops = st.total_drops;
				aux[0] = st.queue_len;
				aux[1] = st.aqm_drops;
				aux[2] = st.flow_queues;
				aux[3] = st.direction;
				aux[4] = st.dequeued;
				aux[5] = st.drop_ring;
			}
			break;
		}
		case AIROHA_NPU_ROLE_TUNNEL:
		case AIROHA_NPU_ROLE_TUNNEL_DECAP: {
			struct airoha_npu_tunnel_stats st;

			memset(&st, 0, sizeof(st));
			app_name = (role == AIROHA_NPU_ROLE_TUNNEL_DECAP) ?
				   "tunnel_decap" : "tunnel_encap";
			rc = npu_mbox_send_rx(np, idx, AIROHA_MFUNC_TUNNEL,
					      AIROHA_NPU_TUN_CMD_GET_STATS,
					      NULL, 0, &st, sizeof(st),
					      &rx_len, &ret_status);
			if (rc == 0 && ret_status == 1 && rx_len >= sizeof(st)) {
				if (role == AIROHA_NPU_ROLE_TUNNEL_DECAP) {
					processed = st.decap_ok;
					secondary = st.encap_ok;
				} else {
					processed = st.encap_ok;
					secondary = st.decap_ok;
				}
				drops = (u64)st.mtu_errors + st.fmt_errors +
					st.room_errors;
				aux[0] = st.encap_ok;
				aux[1] = st.decap_ok;
				aux[2] = st.mtu_errors;
				aux[3] = st.fmt_errors;
				aux[4] = st.room_errors;
				aux[5] = st.direction;
			}
			break;
		}
		case AIROHA_NPU_ROLE_M2U: {
			u32 words[16];

			memset(words, 0, sizeof(words));
			app_name = "m2u";
			rc = npu_mbox_send_rx(np, idx, AIROHA_MFUNC_M2U, 0U,
					      NULL, 0, words, sizeof(words),
					      &rx_len, &ret_status);
			if (rc == 0 && ret_status == 1 &&
			    rx_len >= sizeof(words)) {
				processed = words[3];
				secondary = words[6];
				drops = (u64)words[4] + words[5];
				aux[0] = words[1];
				aux[1] = words[2];
				aux[2] = words[4];
				aux[3] = words[5];
			}
			break;
		}
		case AIROHA_NPU_ROLE_DBA: {
			u32 words[16];

			memset(words, 0, sizeof(words));
			app_name = "dba";
			rc = npu_mbox_send_rx(np, idx, AIROHA_MFUNC_DBA, 2U,
					      NULL, 0, words, sizeof(words),
					      &rx_len, &ret_status);
			if (rc == 0 && ret_status == 1 &&
			    rx_len >= sizeof(words)) {
				processed = words[4];
				secondary = words[5];
				drops = 0;
				aux[0] = words[6];
				aux[1] = words[7];
				aux[2] = words[8];
				aux[3] = words[9];
				aux[4] = words[3];
			}
			break;
		}
		default:
			continue;
		}

		state = (rc == 0 && ret_status == 1) ? 1U : 2U;
		hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
				  cb->nlh->nlmsg_seq, &airoha_npu_genl_family,
				  NLM_F_MULTI, AIROHA_NPU_CMD_GET_APP_STATS);
		if (!hdr)
			break;
		if (nla_put_u32(skb, AIROHA_NPU_A_HART, idx) ||
		    nla_put_u32(skb, AIROHA_NPU_A_ROLE, role) ||
		    nla_put_string(skb, AIROHA_NPU_A_APP_NAME, app_name) ||
		    nla_put_u32(skb, AIROHA_NPU_A_APP_STATE, state) ||
		    nla_put_u64_64bit(skb, AIROHA_NPU_A_STAT_PROCESSED,
				      processed, AIROHA_NPU_A_UNSPEC) ||
		    nla_put_u64_64bit(skb, AIROHA_NPU_A_STAT_SECONDARY,
				      secondary, AIROHA_NPU_A_UNSPEC) ||
		    nla_put_u64_64bit(skb, AIROHA_NPU_A_STAT_DROPS,
				      drops, AIROHA_NPU_A_UNSPEC) ||
		    nla_put_u32(skb, AIROHA_NPU_A_STAT_AUX0, aux[0]) ||
		    nla_put_u32(skb, AIROHA_NPU_A_STAT_AUX1, aux[1]) ||
		    nla_put_u32(skb, AIROHA_NPU_A_STAT_AUX2, aux[2]) ||
		    nla_put_u32(skb, AIROHA_NPU_A_STAT_AUX3, aux[3]) ||
		    nla_put_u32(skb, AIROHA_NPU_A_STAT_AUX4, aux[4]) ||
		    nla_put_u32(skb, AIROHA_NPU_A_STAT_AUX5, aux[5])) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		genlmsg_end(skb, hdr);
	}
	cb->args[0] = idx;
	return skb->len;
}

static const struct genl_ops npu_genl_ops[] = {
	{
		.cmd = AIROHA_NPU_CMD_GET_HARTS,
		.flags = GENL_ADMIN_PERM,
		.dumpit = npu_get_harts_dumpit,
	},
	{
		.cmd = AIROHA_NPU_CMD_SET_ROLE,
		.flags = GENL_ADMIN_PERM,
		.doit = npu_set_role_doit,
	},
	{
		.cmd = AIROHA_NPU_CMD_RESET_HART,
		.flags = GENL_ADMIN_PERM,
		.doit = npu_reset_hart_doit,
	},
	{
		.cmd = AIROHA_NPU_CMD_SET_POWER,
		.flags = GENL_ADMIN_PERM,
		.doit = npu_set_power_doit,
	},
	{
		.cmd = AIROHA_NPU_CMD_GET_PLUGINS,
		.flags = GENL_ADMIN_PERM,
		.dumpit = npu_get_plugins_dumpit,
	},
	{
		.cmd = AIROHA_NPU_CMD_GET_MAILBOX_STATS,
		.flags = GENL_ADMIN_PERM,
		.doit = npu_get_mailbox_stats_doit,
	},
	{
		.cmd = AIROHA_NPU_CMD_GET_APP_STATS,
		.flags = GENL_ADMIN_PERM,
		.dumpit = npu_get_app_stats_dumpit,
	},
};

static struct genl_family airoha_soc_genl_family;

struct soc_mmio_view {
	const struct airoha_soc_bus_export *bus;
	void __iomem *fe;
	void __iomem *qdma0;
	void __iomem *qdma1;
	bool fe_mapped;
	bool qdma0_mapped;
	bool qdma1_mapped;
};

static int soc_mmio_acquire(struct soc_mmio_view *v, bool need_fe,
			    bool need_qdma)
{
	memset(v, 0, sizeof(*v));
	v->bus = airoha_soc_bus_get();
	if (v->bus) {
		v->fe = v->bus->fe_base;
		v->qdma0 = v->bus->qdma0_base;
		v->qdma1 = v->bus->qdma1_base;
	}
	if (need_fe && !v->fe) {
		v->fe = ioremap(AIROHA_FE_BASE, 0x2000);
		if (!v->fe)
			goto err;
		v->fe_mapped = true;
	}
	if (need_qdma && !v->qdma0) {
		v->qdma0 = ioremap(AIROHA_QDMA0_LAN_BASE, 0x1200);
		if (!v->qdma0)
			goto err;
		v->qdma0_mapped = true;
	}
	if (need_qdma && !v->qdma1) {
		v->qdma1 = ioremap(AIROHA_QDMA1_WAN_BASE, 0x1200);
		if (!v->qdma1)
			goto err;
		v->qdma1_mapped = true;
	}
	return 0;
err:
	if (v->qdma1_mapped)
		iounmap(v->qdma1);
	if (v->qdma0_mapped)
		iounmap(v->qdma0);
	if (v->fe_mapped)
		iounmap(v->fe);
	if (v->bus)
		airoha_soc_bus_put(v->bus);
	return -ENOMEM;
}

static void soc_mmio_release(struct soc_mmio_view *v)
{
	if (v->qdma1_mapped && v->qdma1)
		iounmap(v->qdma1);
	if (v->qdma0_mapped && v->qdma0)
		iounmap(v->qdma0);
	if (v->fe_mapped && v->fe)
		iounmap(v->fe);
	if (v->bus)
		airoha_soc_bus_put(v->bus);
}

static u32 airoha_soc_canonical_family(u32 raw)
{
	switch (raw) {
	case 0x000eU:
	case 0x7581U:
		return 0x7581U;
	case 0x7583U:
		return 0x7583U;
	case 0x7552U:
		return 0x7552U;
	case 0U:
		return of_machine_is_compatible("airoha,en7583") ? 0x7583U :
		       of_machine_is_compatible("airoha,en7552") ? 0x7552U :
		       0x7581U;
	default:
		return raw;
	}
}

static int airoha_soc_get_caps_doit(struct sk_buff *skb,
				    struct genl_info *info)
{
	struct airoha_npu *np = READ_ONCE(g_npu);
	struct sk_buff *msg;
	void *hdr;
	u32 family, revision, harts;
	u8 has_ppe2, has_fttr;

	if (np) {
		family = airoha_soc_canonical_family(np->chip_family);
		revision = np->chip_revision;
		harts = np->info.active_harts;
	} else {
		family = airoha_soc_canonical_family(0);
		revision = 0;
		harts = (family == 0x7583U) ? 6U : (family == 0x7552U) ? 2U : 8U;
	}
	has_ppe2 = family == 0x7581U || harts == 8U;
	has_fttr = of_machine_is_compatible("h3c,hm2004-du") || harts == 6U;

	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &airoha_soc_genl_family, 0, AIROHA_SOC_CMD_GET_CAPS);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}
	if (nla_put_u32(msg, AIROHA_SOC_A_CHIP_FAMILY, family) ||
	    nla_put_u32(msg, AIROHA_SOC_A_CHIP_REVISION, revision) ||
	    nla_put_u32(msg, AIROHA_SOC_A_HART_COUNT, harts) ||
	    nla_put_u8(msg, AIROHA_SOC_A_HAS_PPE2, has_ppe2) ||
	    nla_put_u8(msg, AIROHA_SOC_A_HAS_FTTR_OLT, has_fttr) ||
	    nla_put_u32(msg, AIROHA_SOC_A_DRIVER_ABI, AIROHA_NL_VERSION)) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int airoha_soc_get_fe_status_doit(struct sk_buff *skb,
					 struct genl_info *info)
{
	struct soc_mmio_view mm;
	struct sk_buff *msg;
	void *hdr;
	u32 sta2, sta1, st2, p2, total, rx_ok, rx_drop, q0_free, q1_free;
	int ret;

	ret = soc_mmio_acquire(&mm, true, true);
	if (ret)
		return ret;

	sta2 = ioread32(mm.fe + PPE_PSE_PORT_Q_USE_STA2_REG);
	sta1 = ioread32(mm.fe + PPE_PSE_IQ_STA1_REG);
	st2 = ioread32(mm.fe + PPE_PSE_IQ_STA2_REG);
	p2 = (sta2 >> PPE_PSE_P2_IQ_SHIFT) & PPE_PSE_P2_IQ_MASK;
	total = ((sta1 >> PPE_PSE_IQ_P0_SHIFT) & 0xffU) +
		((sta1 >> PPE_PSE_IQ_P1_SHIFT) & 0xffU) +
		((sta1 >> PPE_PSE_IQ_P2_SHIFT) & 0xffU) +
		((st2 >> PPE_PSE_IQ_P4_SHIFT) & 0xffU) +
		((st2 >> PPE_PSE_IQ_P5_SHIFT) & 0xffU) +
		((st2 >> PPE_PSE_IQ_P6_SHIFT) & 0xffU);
	rx_ok = ioread32(mm.fe + AIROHA_FE_GDMA2_RX_OKCNT_REG);
	rx_drop = ioread32(mm.fe + AIROHA_FE_GDMA2_RX_OVDROPCNT_REG);
	q0_free = ioread32(mm.qdma0 + AIROHA_QDMA_LMGR_FREE_DSCP_CNT) &
		  AIROHA_QDMA_LMGR_FREE_MASK;
	q1_free = ioread32(mm.qdma1 + AIROHA_QDMA_LMGR_FREE_DSCP_CNT) &
		  AIROHA_QDMA_LMGR_FREE_MASK;
	soc_mmio_release(&mm);

	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &airoha_soc_genl_family, 0,
			  AIROHA_SOC_CMD_GET_FE_STATUS);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}
	if (nla_put_u32(msg, AIROHA_SOC_A_P2_IQ_PCNT, p2) ||
	    nla_put_u32(msg, AIROHA_SOC_A_TOTAL_IQ_PCNT, total) ||
	    nla_put_u32(msg, AIROHA_SOC_A_GDMA2_RX_OK, rx_ok) ||
	    nla_put_u32(msg, AIROHA_SOC_A_GDMA2_RX_DROP, rx_drop) ||
	    nla_put_u32(msg, AIROHA_SOC_A_QDMA0_FREE_DSCP, q0_free) ||
	    nla_put_u32(msg, AIROHA_SOC_A_QDMA1_FREE_DSCP, q1_free)) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int soc_put_pcs_netdev(struct sk_buff *msg, u32 idx,
			      struct net_device *ndev, u32 resets)
{
	struct ethtool_link_ksettings ks;
	u8 link = netif_carrier_ok(ndev) ? 1 : 0;
	u32 speed = 0;
	u8 rate_adapt;

	memset(&ks, 0, sizeof(ks));
	if (ndev->ethtool_ops && ndev->ethtool_ops->get_link_ksettings &&
	    __ethtool_get_link_ksettings(ndev, &ks) == 0 &&
	    ks.base.speed != (u32)SPEED_UNKNOWN)
		speed = ks.base.speed;
	else if (link)
		speed = 1000U;
	rate_adapt = (speed >= 2500U) ? 1 : 0;

	if (nla_put_u32(msg, AIROHA_SOC_A_PCS_PORT, idx) ||
	    nla_put_u8(msg, AIROHA_SOC_A_PCS_LINK, link) ||
	    nla_put_u32(msg, AIROHA_SOC_A_PCS_SPEED_MBPS, speed) ||
	    nla_put_u8(msg, AIROHA_SOC_A_RATE_ADAPTATION, rate_adapt) ||
	    nla_put_u32(msg, AIROHA_SOC_A_GLOBAL_DIGITAL_RESET_COUNT, resets))
		return -EMSGSIZE;
	return 0;
}

static int airoha_soc_get_pcs_doit(struct sk_buff *skb, struct genl_info *info)
{
	static const char *const ifnames[] = {
		"eth0", "eth1", "lan1", "lan2", "lan3", "lan4", "wan", "pon0"
	};
	struct sk_buff *msg;
	void *hdr;
	u32 i, count = 0;

	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &airoha_soc_genl_family, 0, AIROHA_SOC_CMD_GET_PCS);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}

	rtnl_lock();
	for (i = 0; i < ARRAY_SIZE(ifnames); i++) {
		struct net_device *ndev = dev_get_by_name(&init_net, ifnames[i]);

		if (!ndev)
			continue;
		if (soc_put_pcs_netdev(msg, i, ndev, 0)) {
			dev_put(ndev);
			rtnl_unlock();
			genlmsg_cancel(msg, hdr);
			nlmsg_free(msg);
			return -EMSGSIZE;
		}
		dev_put(ndev);
		count++;
	}
	rtnl_unlock();

	if (!count) {
		/* Emit placeholder port 0 when netdevs have not registered yet. */
		if (nla_put_u32(msg, AIROHA_SOC_A_PCS_PORT, 0) ||
		    nla_put_u8(msg, AIROHA_SOC_A_PCS_LINK, 0) ||
		    nla_put_u32(msg, AIROHA_SOC_A_PCS_SPEED_MBPS, 0) ||
		    nla_put_u8(msg, AIROHA_SOC_A_RATE_ADAPTATION, 0) ||
		    nla_put_u32(msg, AIROHA_SOC_A_GLOBAL_DIGITAL_RESET_COUNT, 0)) {
			genlmsg_cancel(msg, hdr);
			nlmsg_free(msg);
			return -EMSGSIZE;
		}
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int airoha_soc_get_ppe_doit(struct sk_buff *skb, struct genl_info *info)
{
	u32 (*used_fn)(u32 *, u32 *);
	struct soc_mmio_view mm;
	struct sk_buff *msg;
	void *hdr;
	u32 sram = 0, dram = 0, total = 0, unbind_age = 0;
	u8 ppe2_present = 0;
	int ret;

	ret = soc_mmio_acquire(&mm, true, false);
	if (ret)
		return ret;
	ppe2_present = !!(ioread32(mm.fe + 0x1c00U + AIROHA_PPE_GLO_CFG) & PPE_GLO_EN);
	unbind_age = (ioread32(mm.fe + 0x0c00U + AIROHA_PPE_UNB_AGE) >>
		      PPE_UNB_AGE_DELTA_SHIFT) & PPE_UNB_AGE_DELTA_MASK;
	soc_mmio_release(&mm);

	used_fn = symbol_get(airoha_ppe_entries_used);
	if (used_fn) {
		total = used_fn(&sram, &dram);
		symbol_put(airoha_ppe_entries_used);
	}

	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &airoha_soc_genl_family, 0, AIROHA_SOC_CMD_GET_PPE);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}
	if (nla_put_u32(msg, AIROHA_SOC_A_PPE_ENTRIES, total) ||
	    nla_put_u32(msg, AIROHA_SOC_A_PPE2_ENTRIES, ppe2_present ? sram / 2U : 0U) ||
	    nla_put_u32(msg, AIROHA_SOC_A_PPE_DRAM_ENTRIES, dram) ||
	    nla_put_u32(msg, AIROHA_SOC_A_PPE_UNBIND_AGE, unbind_age) ||
	    nla_put_u8(msg, AIROHA_SOC_A_HAS_PPE2, ppe2_present)) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int airoha_soc_get_bosa_doit(struct sk_buff *skb, struct genl_info *info)
{
	const struct airoha_bosa_ops *(*get_fn)(void);
	const struct airoha_bosa_ops *ops;
	struct airoha_bosa_telemetry t;
	struct sk_buff *msg;
	void *hdr;
	int ret;

	get_fn = symbol_get(airoha_bosa_get_ops);
	if (!get_fn)
		return -ENODEV;
	ops = get_fn();
	if (!ops || !ops->get_telemetry) {
		symbol_put(airoha_bosa_get_ops);
		return -ENODEV;
	}
	memset(&t, 0, sizeof(t));
	ret = ops->get_telemetry(&t);
	symbol_put(airoha_bosa_get_ops);
	if (ret)
		return ret;

	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &airoha_soc_genl_family, 0, AIROHA_SOC_CMD_GET_BOSA);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}
	if (nla_put_u8(msg, AIROHA_SOC_A_TX_DISABLE, t.tx_disable ? 1 : 0) ||
	    nla_put_u32(msg, AIROHA_SOC_A_TX_POWER_UW, t.tx_power_uw) ||
	    nla_put_u32(msg, AIROHA_SOC_A_RX_POWER_UW, t.rx_power_uw) ||
	    nla_put_u32(msg, AIROHA_SOC_A_VOLTAGE_MV, t.voltage_mv) ||
	    nla_put_s32(msg, AIROHA_SOC_A_TEMPERATURE_MC, t.temperature_mc) ||
	    nla_put_u32(msg, AIROHA_SOC_A_BIAS_UA, t.bias_ua) ||
	    nla_put_string(msg, AIROHA_SOC_A_BOSA_VENDOR, t.vendor)) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static const struct genl_ops airoha_soc_genl_ops[] = {
	{
		.cmd = AIROHA_SOC_CMD_GET_CAPS,
		.flags = GENL_ADMIN_PERM,
		.doit = airoha_soc_get_caps_doit,
	},
	{
		.cmd = AIROHA_SOC_CMD_GET_FE_STATUS,
		.flags = GENL_ADMIN_PERM,
		.doit = airoha_soc_get_fe_status_doit,
	},
	{
		.cmd = AIROHA_SOC_CMD_GET_PCS,
		.flags = GENL_ADMIN_PERM,
		.doit = airoha_soc_get_pcs_doit,
	},
	{
		.cmd = AIROHA_SOC_CMD_GET_PPE,
		.flags = GENL_ADMIN_PERM,
		.doit = airoha_soc_get_ppe_doit,
	},
	{
		.cmd = AIROHA_SOC_CMD_GET_BOSA,
		.flags = GENL_ADMIN_PERM,
		.doit = airoha_soc_get_bosa_doit,
	},
};

static struct genl_family airoha_soc_genl_family = {
	.name = AIROHA_NL_SOC_FAMILY,
	.version = AIROHA_NL_VERSION,
	.maxattr = AIROHA_SOC_A_MAX,
	.module = THIS_MODULE,
	.ops = airoha_soc_genl_ops,
	.n_ops = ARRAY_SIZE(airoha_soc_genl_ops),
};

static struct genl_family airoha_npu_genl_family = {
	.name = AIROHA_NL_NPU_FAMILY,
	.version = AIROHA_NL_VERSION,
	.maxattr = AIROHA_NPU_A_MAX,
	.module = THIS_MODULE,
	.ops = npu_genl_ops,
	.n_ops = ARRAY_SIZE(npu_genl_ops),
	.policy = npu_policy,
};

/* ---------------------------------------------------------------------- */
/* Probe / remove                                                         */
/* ---------------------------------------------------------------------- */

static int npu_map_pages(struct airoha_npu *np, struct platform_device *pdev)
{
	struct device_node *mem_np;
	struct reserved_mem *rmem = NULL;
	struct resource *res;
	resource_size_t l2_len = np->info.l2_size;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (res) {
		l2_len = resource_size(res);
		np->l2 = devm_ioremap(&pdev->dev, res->start, l2_len);
	} else {
		np->l2 = devm_ioremap(&pdev->dev, AIROHA_NPU_L2_SRAM_BASE,
				      np->info.l2_size);
	}
	if (!np->l2)
		return -ENOMEM;

	mem_np = of_parse_phandle(pdev->dev.of_node, "memory-region", 0);
	if (mem_np) {
		rmem = of_reserved_mem_lookup(mem_np);
		of_node_put(mem_np);
	}
	if (rmem && rmem->size >= l2_len) {
		if (of_device_is_compatible(pdev->dev.of_node, "airoha,an7581-npu") &&
		    rmem->base != 0x84000000U) {
			dev_err(&pdev->dev,
				"npu memory-region base %pa != 0x84000000 (firmware is -fno-pic)\n",
				&rmem->base);
			return -EINVAL;
		}
		np->fw_phys = rmem->base;
		np->fw_size = rmem->size;
	} else {
		np->fw_phys = 0x84000000U;
		np->fw_size = l2_len;
	}

	np->fw_area = devm_ioremap(&pdev->dev, np->fw_phys, l2_len);
	if (!np->fw_area)
		return -ENOMEM;
	np->fw_map_len = l2_len;
	np->shared = devm_ioremap(&pdev->dev, AIROHA_NPU_SHARED_SRAM_BASE,
				  AIROHA_NPU_SHARED_SRAM_SIZE);
	np->cluster = devm_ioremap(&pdev->dev, AIROHA_NPU_CLUSTER_BASE, 0x1000);
	np->mbox = devm_ioremap(&pdev->dev, AIROHA_NPU_MBOX_BASE, 0x1000);
	np->chip_scu = devm_ioremap(&pdev->dev, AIROHA_CHIP_SCU_BASE, 0x1000);
	if (!np->shared || !np->cluster || !np->mbox || !np->chip_scu)
		return -ENOMEM;
	return 0;
}

static int npu_load_firmware(struct airoha_npu *np)
{
	const struct firmware *fw;
	int ret;

	/* request_firmware_direct: no 60 s user-helper fallback path. */
	ret = request_firmware_direct(&fw, rv32_firmware, np->dev);
	if (ret)
		return ret;
	if (fw->size > np->info.l2_size || fw->size > np->fw_map_len) {
		release_firmware(fw);
		return -E2BIG;
	}
	memset_io(np->fw_area, 0, min_t(size_t, np->fw_map_len, np->info.l2_size));
	wmb();
	memcpy_toio(np->fw_area, fw->data, fw->size);
	np->fw_bytes = fw->size;
	release_firmware(fw);

	ret = request_firmware_direct(&fw, data_firmware, np->dev);
	if (ret)
		return ret;
	if (fw->size > AIROHA_NPU_SHARED_SRAM_SIZE) {
		release_firmware(fw);
		return -E2BIG;
	}
	memcpy_toio(np->shared, fw->data, fw->size);
	release_firmware(fw);
	mb();
	return 0;
}

/* ---------------------------------------------------------------------- */
/* /proc/airoha_npu/{sched,tcn,tcn_infer} cooperative scheduler & 1D-TCN  */
/* ---------------------------------------------------------------------- */

#define NPU_TCN_MAX_BATCH_WANS	16U
#define NPU_TCN_INFER_MAX_BUF	16384U

static bool npu_hart0_ready(struct airoha_npu *np)
{
	return np && np->harts[0].online && np->harts[0].clock_on;
}

static int npu_sched_proc_show(struct seq_file *m, void *v)
{
	struct airoha_npu *np = m->private;
	struct airoha_npu_sched_stats st;
	u32 rx_len = 0, status = 0;
	unsigned int h;
	int ret;

	if (!npu_hart0_ready(np)) {
		seq_puts(m, "online=0\n");
		return 0;
	}
	memset(&st, 0, sizeof(st));
	ret = npu_mbox_send_rx(np, 0, AIROHA_MFUNC_SCHED,
			       AIROHA_NPU_SCHED_CMD_GET_STATS,
			       NULL, 0, &st, sizeof(st), &rx_len, &status);
	if (ret || status != 1U || rx_len < sizeof(st)) {
		seq_printf(m, "online=0\nerror=%d\nstatus=%u\n", ret, status);
		return 0;
	}

	seq_puts(m, "online=1\n");
	seq_printf(m, "mode=%s\n",
		   st.mode == AIROHA_NPU_SCHED_MODE_AUTO ? "auto" : "pinned");
	seq_printf(m, "mode_id=%u\n", st.mode);
	seq_printf(m, "worker_mask=0x%02x\n", st.worker_mask);
	seq_printf(m, "active_workers=0x%02x\n", st.active_workers);
	seq_printf(m, "bg_budget_us=%u\n", st.bg_budget_us);
	seq_printf(m, "hot_thresh_x10=%u\n", st.hot_thresh_x10);
	seq_printf(m, "jobs_enqueued=%u\n", st.jobs_enqueued);
	seq_printf(m, "jobs_completed=%u\n", st.jobs_completed);
	seq_printf(m, "jobs_stolen=%u\n", st.jobs_stolen);
	seq_printf(m, "rt_jobs=%u\n", st.rt_jobs);
	seq_printf(m, "bg_slices=%u\n", st.bg_slices);
	seq_printf(m, "bg_pending=%u\n", st.bg_pending);
	seq_printf(m, "last_worker_hart=%u\n", st.last_worker_hart);
	seq_printf(m, "last_ping_ran=%u\n", np->sched_ping_ran ? 1U : 0U);
	if (np->sched_ping_ran) {
		seq_printf(m, "last_ping_hart=%u\n",
			   np->sched_last_ping.exec_hart);
		seq_printf(m, "last_ping_prio=%s\n",
			   np->sched_last_ping.prio == AIROHA_NPU_SCHED_PRIO_BG ?
			   "bg" : "rt");
		seq_printf(m, "last_ping_us=%u\n",
			   np->sched_last_ping.latency_us);
		seq_printf(m, "last_ping_seq=%u\n", np->sched_last_ping.seq);
	}
	for (h = 0; h < np->info.active_harts; h++) {
		seq_printf(m,
			   "hart%u_role_mask=0x%03x hart%u_jobs=%u hart%u_bg_slices=%u hart%u_busy_x10=%u\n",
			   h, st.role_mask[h], h, st.hart_jobs[h],
			   h, st.hart_bg_slices[h], h, st.busy_pct_x10[h]);
	}
	return 0;
}

static int npu_sched_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, npu_sched_proc_show, pde_data(inode));
}

static ssize_t npu_sched_proc_write(struct file *file, const char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	struct airoha_npu *np = pde_data(file_inode(file));
	char kbuf[256];
	char *p, *tok;
	struct airoha_npu_sched_stats cur;
	struct airoha_npu_sched_cfg cfg;
	bool cfg_dirty = false;
	u32 rx_len = 0, status = 0;
	int ret;

	if (!npu_hart0_ready(np))
		return -ENODEV;
	if (count == 0)
		return 0;
	if (count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	p = strim(kbuf);
	if (!*p)
		return count;

	if (strcmp(p, "reset") == 0) {
		ret = npu_mbox_send(np, 0, AIROHA_MFUNC_SCHED,
				    AIROHA_NPU_SCHED_CMD_RESET_STATS,
				    NULL, 0, &status);
		return ret ? ret : (status == 1U ? (ssize_t)count : -EIO);
	}

	if (strncmp(p, "ping_job", 8) == 0 || strncmp(p, "ping", 4) == 0) {
		struct airoha_npu_sched_ping_req preq;
		struct airoha_npu_sched_ping_rsp prsp;

		memset(&preq, 0, sizeof(preq));
		memset(&prsp, 0, sizeof(prsp));
		preq.prio = strstr(p, "bg") ? AIROHA_NPU_SCHED_PRIO_BG :
					      AIROHA_NPU_SCHED_PRIO_RT;
		preq.seq = ++np->sched_ping_seq;
		ret = npu_mbox_send_rx(np, 0, AIROHA_MFUNC_SCHED,
				       AIROHA_NPU_SCHED_CMD_PING_JOB,
				       &preq, sizeof(preq),
				       &prsp, sizeof(prsp), &rx_len, &status);
		if (ret)
			return ret;
		if (status != 1U || rx_len < sizeof(prsp))
			return -EIO;
		np->sched_last_ping = prsp;
		np->sched_ping_ran = true;
		return count;
	}

	if (strncmp(p, "role_mask", 9) == 0) {
		struct airoha_npu_sched_role_mask_req rreq;
		unsigned int hart = 0, rmask = 0;
		u32 primary;

		if (sscanf(p + 9, " %u %i", &hart, &rmask) != 2)
			return -EINVAL;
		if (hart >= np->info.active_harts)
			return -EINVAL;
		rreq.hart = hart;
		rreq.role_mask = rmask;
		ret = npu_mbox_send(np, 0, AIROHA_MFUNC_SCHED,
				    AIROHA_NPU_SCHED_CMD_SET_ROLE_MASK,
				    &rreq, sizeof(rreq), &status);
		if (ret)
			return ret;
		if (status != 1U)
			return -EINVAL;
		primary = ioread32(np->shared + 0x80U + (hart << 2));
		if (primary <= AIROHA_NPU_ROLE_MAX)
			np->harts[hart].role = (u8)primary;
		return count;
	}

	/* Read current scheduler configuration before applying partial key=val updates. */
	memset(&cur, 0, sizeof(cur));
	ret = npu_mbox_send_rx(np, 0, AIROHA_MFUNC_SCHED,
			       AIROHA_NPU_SCHED_CMD_GET_STATS,
			       NULL, 0, &cur, sizeof(cur), &rx_len, &status);
	if (ret || status != 1U || rx_len < sizeof(cur))
		return ret ? ret : -EIO;

	cfg.mode = cur.mode;
	cfg.worker_mask = cur.worker_mask;
	cfg.bg_budget_us = cur.bg_budget_us;
	cfg.hot_thresh_x10 = cur.hot_thresh_x10;

	while ((tok = strsep(&p, " \t\r\n")) != NULL) {
		unsigned long v;

		if (!*tok)
			continue;
		if (strncmp(tok, "mode=", 5) == 0) {
			const char *mv = tok + 5;

			if (strcmp(mv, "auto") == 0 || strcmp(mv, "1") == 0)
				cfg.mode = AIROHA_NPU_SCHED_MODE_AUTO;
			else if (strcmp(mv, "pinned") == 0 || strcmp(mv, "0") == 0)
				cfg.mode = AIROHA_NPU_SCHED_MODE_PINNED;
			else
				return -EINVAL;
			cfg_dirty = true;
		} else if (strncmp(tok, "worker_mask=", 12) == 0) {
			if (kstrtoul(tok + 12, 0, &v) != 0)
				return -EINVAL;
			cfg.worker_mask = (u32)v;
			cfg_dirty = true;
		} else if (strncmp(tok, "bg_budget_us=", 13) == 0) {
			if (kstrtoul(tok + 13, 0, &v) != 0)
				return -EINVAL;
			cfg.bg_budget_us = (u32)v;
			cfg_dirty = true;
		} else if (strncmp(tok, "hot_thresh_x10=", 15) == 0) {
			if (kstrtoul(tok + 15, 0, &v) != 0)
				return -EINVAL;
			cfg.hot_thresh_x10 = (u32)v;
			cfg_dirty = true;
		} else if (strncmp(tok, "hot_thresh=", 11) == 0) {
			if (kstrtoul(tok + 11, 0, &v) != 0)
				return -EINVAL;
			cfg.hot_thresh_x10 = (u32)v;
			cfg_dirty = true;
		} else {
			return -EINVAL;
		}
	}

	if (!cfg_dirty)
		return -EINVAL;

	ret = npu_mbox_send(np, 0, AIROHA_MFUNC_SCHED,
			    AIROHA_NPU_SCHED_CMD_SET_CONFIG,
			    &cfg, sizeof(cfg), &status);
	if (ret)
		return ret;
	return status == 1U ? (ssize_t)count : -EINVAL;
}

static const struct proc_ops npu_sched_proc_ops = {
	.proc_open    = npu_sched_proc_open,
	.proc_read    = seq_read,
	.proc_write   = npu_sched_proc_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static u32 npu_q15_to_milli(u32 q15)
{
	return (q15 * 1000U + 16384U) >> 15;
}

static u32 npu_q15_to_tenk(u32 q15)
{
	return (u32)(((u64)q15 * 10000ULL + 16384ULL) >> 15);
}

static u32 npu_q16_to_milli(u32 q16)
{
	return (u32)(((u64)q16 * 1000ULL + 32768ULL) >> 16);
}

static int npu_tcn_proc_show(struct seq_file *m, void *v)
{
	struct airoha_npu *np = m->private;
	struct airoha_npu_tcn_stats st;
	u32 rx_len = 0, status = 0;
	int ret;

	if (!npu_hart0_ready(np)) {
		seq_puts(m, "enabled=0\nengine=offline\n");
		return 0;
	}
	memset(&st, 0, sizeof(st));
	ret = npu_mbox_send_rx(np, 0, AIROHA_MFUNC_TCN,
			       AIROHA_NPU_TCN_CMD_GET_STATS,
			       NULL, 0, &st, sizeof(st), &rx_len, &status);
	if (ret || status != 1U || rx_len < sizeof(st)) {
		seq_printf(m, "enabled=0\nerror=%d\nstatus=%u\n", ret, status);
		return 0;
	}

	seq_printf(m, "enabled=%u\n", st.enabled);
	seq_puts(m, "engine=opennpu_q16\n");
	seq_printf(m, "params=%u\n", st.param_count);
	seq_puts(m, "weights_bytes=1448\n");
	seq_printf(m, "inferences=%u\n", st.inferences);
	seq_printf(m, "train_steps=%u\n", st.train_steps);
	seq_printf(m, "train_batches=%u\n", st.train_batches);
	seq_printf(m, "ring_count=%u\n", st.ring_count);
	seq_printf(m, "ring_cap=%u\n", st.ring_cap);
	seq_printf(m, "mae_count=%u\n", st.mae_count);
	seq_printf(m, "rolling_mae_q15=%u\n", st.rolling_mae_q15);
	seq_printf(m, "rolling_mae_milli=%u\n",
		   npu_q15_to_milli(st.rolling_mae_q15));
	seq_printf(m, "breaker_tripped=%u\n", st.breaker_tripped);
	seq_printf(m, "last_exec_hart=%u\n", st.last_exec_hart);
	seq_printf(m, "last_train_hart=%u\n", st.last_train_hart);
	seq_printf(m, "last_infer_us=%u\n", st.last_infer_us);
	seq_printf(m, "last_train_slice_us=%u\n", st.last_train_slice_us);
	seq_printf(m, "pending_train_steps=%u\n", st.pending_train_steps);
	seq_printf(m, "active_w_bank=%u\n", st.active_w_bank);
	seq_printf(m, "selftest_ran=%u\n", np->tcn_selftest_ran ? 1U : 0U);
	if (np->tcn_selftest_ran) {
		seq_printf(m, "selftest_passed=%u\n",
			   np->tcn_last_selftest.passed);
		seq_printf(m, "selftest_idle_risk_milli=%u\n",
			   npu_q15_to_milli(np->tcn_last_selftest.idle_risk_q15));
		seq_printf(m, "selftest_cong_risk_milli=%u\n",
			   npu_q15_to_milli(np->tcn_last_selftest.cong_risk_q15));
		seq_printf(m, "selftest_exec_hart=%u\n",
			   np->tcn_last_selftest.exec_hart);
		seq_printf(m, "selftest_train_hart=%u\n",
			   np->tcn_last_selftest.train_hart);
		seq_printf(m, "selftest_infer_us=%u\n",
			   np->tcn_last_selftest.infer_us);
		seq_printf(m, "selftest_train_delta=%u\n",
			   np->tcn_last_selftest.train_steps_delta);
	}
	return 0;
}

static int npu_tcn_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, npu_tcn_proc_show, pde_data(inode));
}

static ssize_t npu_tcn_proc_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct airoha_npu *np = pde_data(file_inode(file));
	char kbuf[64];
	char *p;
	u32 rx_len = 0, status = 0;
	int ret;

	if (!npu_hart0_ready(np))
		return -ENODEV;
	if (count == 0)
		return 0;
	if (count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	p = strim(kbuf);

	if (strcmp(p, "reset") == 0) {
		ret = npu_mbox_send(np, 0, AIROHA_MFUNC_TCN,
				    AIROHA_NPU_TCN_CMD_RESET,
				    NULL, 0, &status);
		if (ret)
			return ret;
		if (status != 1U)
			return -EIO;
		np->tcn_selftest_ran = false;
		return count;
	}

	if (strcmp(p, "selftest") == 0) {
		struct airoha_npu_tcn_selftest_rsp srsp;

		memset(&srsp, 0, sizeof(srsp));
		ret = npu_mbox_send_rx(np, 0, AIROHA_MFUNC_TCN,
				       AIROHA_NPU_TCN_CMD_SELFTEST,
				       NULL, 0, &srsp, sizeof(srsp),
				       &rx_len, &status);
		if (ret)
			return ret;
		if (status != 1U || rx_len < sizeof(srsp))
			return -EIO;
		np->tcn_last_selftest = srsp;
		np->tcn_selftest_ran = true;
		return count;
	}

	return -EINVAL;
}

static const struct proc_ops npu_tcn_proc_ops = {
	.proc_open    = npu_tcn_proc_open,
	.proc_read    = seq_read,
	.proc_write   = npu_tcn_proc_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* Parse a decimal float in [0.0, 1.0] into Q15 [0..32768] without FPU. */
static bool npu_parse_unit_q15(const char **pp, u16 *out_q15)
{
	const char *s = *pp;
	bool neg = false;
	u64 int_part = 0;
	u64 frac_part = 0;
	u64 frac_scale = 1;
	bool saw_digit = false;
	u64 scaled;

	while (*s == ' ' || *s == '\t')
		s++;
	if (*s == '-') {
		neg = true;
		s++;
	} else if (*s == '+') {
		s++;
	}
	while (*s >= '0' && *s <= '9') {
		saw_digit = true;
		if (int_part < 1000ULL)
			int_part = int_part * 10ULL + (u64)(*s - '0');
		s++;
	}
	if (*s == '.') {
		s++;
		while (*s >= '0' && *s <= '9') {
			saw_digit = true;
			if (frac_scale < 100000ULL) {
				frac_part = frac_part * 10ULL + (u64)(*s - '0');
				frac_scale *= 10ULL;
			}
			s++;
		}
	}
	if (!saw_digit)
		return false;

	*pp = s;
	if (neg) {
		*out_q15 = 0;
		return true;
	}
	if (int_part >= 1ULL) {
		*out_q15 = 32768U;
		return true;
	}
	scaled = (frac_part * 32768ULL + (frac_scale >> 1)) / frac_scale;
	if (scaled > 32768ULL)
		scaled = 32768ULL;
	*out_q15 = (u16)scaled;
	return true;
}

static bool npu_parse_uint_tok(const char **pp, u32 *out_val)
{
	const char *s = *pp;
	u32 val = 0;
	bool saw = false;

	while (*s == ' ' || *s == '\t')
		s++;
	while (*s >= '0' && *s <= '9') {
		saw = true;
		val = val * 10U + (u32)(*s - '0');
		s++;
	}
	if (!saw)
		return false;
	*pp = s;
	*out_val = val;
	return true;
}

static void npu_sanitize_wan_id(char *dst, size_t cap, const char *src,
				size_t len)
{
	size_t i, j = 0;

	for (i = 0; i < len && j + 1 < cap; i++) {
		unsigned char c = (unsigned char)src[i];

		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')
			dst[j++] = (char)c;
	}
	dst[j] = '\0';
}

struct npu_tcn_batch_out {
	char id[32];
	struct airoha_npu_tcn_infer_rsp rsp;
};

static ssize_t npu_tcn_infer_read(struct file *file, char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct airoha_npu *np = pde_data(file_inode(file));
	ssize_t ret;

	mutex_lock(&np->tcn_io_lock);
	if (np->tcn_last_json_len == 0) {
		np->tcn_last_json_len = scnprintf(np->tcn_last_json,
						  sizeof(np->tcn_last_json),
						  "{\"ok\":false,\"error\":\"no_request\"}\n");
	}
	ret = simple_read_from_buffer(ubuf, count, ppos,
				      np->tcn_last_json, np->tcn_last_json_len);
	mutex_unlock(&np->tcn_io_lock);
	return ret;
}

static ssize_t npu_tcn_infer_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct airoha_npu *np = pde_data(file_inode(file));
	char *buf, *cur, *line;
	struct npu_tcn_batch_out *outs;
	unsigned int n_outs = 0;
	bool do_train = false;
	u32 sum_infer_us = 0;
	u32 last_exec_hart = 0;
	u32 last_train_hart = 0;
	u32 last_inferences = 0;
	u32 last_train_steps = 0;
	u32 last_ring_count = 0;
	u32 last_mae_q15 = 0;
	u8 last_breaker = 0;
	u32 trained_queued = 0;
	int pos = 0;
	unsigned int i;

	if (!npu_hart0_ready(np))
		return -ENODEV;
	if (count == 0 || count > NPU_TCN_INFER_MAX_BUF)
		return -EINVAL;

	buf = kmalloc(count + 1, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (copy_from_user(buf, ubuf, count)) {
		kfree(buf);
		return -EFAULT;
	}
	buf[count] = '\0';

	outs = kcalloc(NPU_TCN_MAX_BATCH_WANS, sizeof(*outs), GFP_KERNEL);
	if (!outs) {
		kfree(buf);
		return -ENOMEM;
	}

	mutex_lock(&np->tcn_io_lock);

	cur = buf;
	while ((line = strsep(&cur, "\n")) != NULL) {
		const char *p = line;
		const char *id_start;
		size_t id_len;
		u32 base_w = 1, has_lbl = 0, seq_len = 0;
		u16 lbl_c = 0, lbl_s = 32768;
		struct airoha_npu_tcn_infer_req req;
		struct airoha_npu_tcn_infer_rsp rsp;
		u32 rx_len = 0, status = 0;
		u32 got = 0;
		int ret;

		while (*p == ' ' || *p == '\t' || *p == '\r')
			p++;
		if (!*p)
			continue;
		if (strncmp(p, "TRAIN=1", 7) == 0) {
			do_train = true;
			continue;
		}
		if (strncmp(p, "WAN ", 4) != 0)
			continue;
		p += 4;
		while (*p == ' ' || *p == '\t')
			p++;
		id_start = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\r')
			p++;
		id_len = (size_t)(p - id_start);
		if (id_len == 0)
			continue;
		if (!npu_parse_uint_tok(&p, &base_w) ||
		    !npu_parse_uint_tok(&p, &has_lbl) ||
		    !npu_parse_unit_q15(&p, &lbl_c) ||
		    !npu_parse_unit_q15(&p, &lbl_s) ||
		    !npu_parse_uint_tok(&p, &seq_len))
			continue;

		if (seq_len < 1U)
			seq_len = 1U;
		if (seq_len > AIROHA_NPU_TCN_SEQ_LEN)
			seq_len = AIROHA_NPU_TCN_SEQ_LEN;

		memset(&req, 0, sizeof(req));
		req.wan_idx = (u16)n_outs;
		req.base_weight = (u16)clamp_t(u32, base_w, 1U, 100U);
		req.flags = (has_lbl ? AIROHA_NPU_TCN_F_HAS_LABEL : 0U) |
			    (do_train ? AIROHA_NPU_TCN_F_DO_TRAIN : 0U);
		req.label_risk_q15 = lbl_c;
		req.label_stab_q15 = lbl_s;

		for (i = 0; i < seq_len; i++) {
			char *fline = strsep(&cur, "\n");
			const char *fp;
			u16 f0, f1, f2, f3, f4;

			if (!fline)
				break;
			fp = fline;
			if (npu_parse_unit_q15(&fp, &f0) &&
			    npu_parse_unit_q15(&fp, &f1) &&
			    npu_parse_unit_q15(&fp, &f2) &&
			    npu_parse_unit_q15(&fp, &f3) &&
			    npu_parse_unit_q15(&fp, &f4)) {
				req.x_q15[got][0] = f0;
				req.x_q15[got][1] = f1;
				req.x_q15[got][2] = f2;
				req.x_q15[got][3] = f3;
				req.x_q15[got][4] = f4;
				got++;
			}
		}
		if (got == 0 || n_outs >= NPU_TCN_MAX_BATCH_WANS)
			continue;
		req.seq_len = (u8)got;

		memset(&rsp, 0, sizeof(rsp));
		ret = npu_mbox_send_rx(np, 0, AIROHA_MFUNC_TCN,
				       AIROHA_NPU_TCN_CMD_INFER,
				       &req, sizeof(req),
				       &rsp, sizeof(rsp), &rx_len, &status);
		if (ret || status != 1U || rx_len < sizeof(rsp))
			continue;

		npu_sanitize_wan_id(outs[n_outs].id, sizeof(outs[n_outs].id),
				    id_start, id_len);
		if (outs[n_outs].id[0] == '\0')
			scnprintf(outs[n_outs].id, sizeof(outs[n_outs].id),
				  "wan%u", n_outs);
		outs[n_outs].rsp = rsp;
		n_outs++;

		sum_infer_us += rsp.infer_us;
		last_exec_hart = rsp.exec_hart;
		last_train_hart = rsp.last_train_hart;
		last_inferences = rsp.inferences;
		last_train_steps = rsp.train_steps;
		last_ring_count = rsp.ring_count;
		last_mae_q15 = rsp.rolling_mae_q15;
		last_breaker = rsp.breaker_tripped;
		if (rsp.train_queued)
			trained_queued++;
	}

	if (n_outs == 0) {
		np->tcn_last_json_len = scnprintf(np->tcn_last_json,
						  sizeof(np->tcn_last_json),
						  "{\"ok\":false,\"engine\":\"opennpu_q16\",\"error\":\"empty_batch\"}\n");
	} else {
		u32 mae_10k = npu_q15_to_tenk(last_mae_q15);

		pos = scnprintf(np->tcn_last_json, sizeof(np->tcn_last_json),
				"{\"ok\":true,\"engine\":\"opennpu_q16\",\"exec_hart\":%u,"
				"\"last_train_hart\":%u,\"infer_us\":%u,\"params\":362,"
				"\"weights_bytes\":1448,\"state_kb\":91,\"inferences\":%u,"
				"\"train_steps\":%u,\"samples\":%u,\"rolling_mae\":%u.%04u,"
				"\"breaker_tripped\":%s,\"trained_now\":%u,\"wans\":{",
				last_exec_hart, last_train_hart, sum_infer_us,
				last_inferences, last_train_steps, last_ring_count,
				mae_10k / 10000U, mae_10k % 10000U,
				last_breaker ? "true" : "false", trained_queued);
		for (i = 0; i < n_outs; i++) {
			u32 r_m = npu_q15_to_milli(outs[i].rsp.risk_q15);
			u32 s_m = npu_q15_to_milli(outs[i].rsp.stability_q15);
			u32 f_m = npu_q16_to_milli(outs[i].rsp.factor_q16);

			pos += scnprintf(np->tcn_last_json + pos,
					 sizeof(np->tcn_last_json) - pos,
					 "%s\"%s\":{\"risk\":%u.%03u,\"stability\":%u.%03u,"
					 "\"factor\":%u.%03u,\"eff_weight\":%u,"
					 "\"formula_fallback\":%s,\"exec_hart\":%u,\"infer_us\":%u}",
					 i ? "," : "", outs[i].id,
					 r_m / 1000U, r_m % 1000U,
					 s_m / 1000U, s_m % 1000U,
					 f_m / 1000U, f_m % 1000U,
					 outs[i].rsp.eff_weight,
					 outs[i].rsp.formula_fallback ? "true" : "false",
					 outs[i].rsp.exec_hart, outs[i].rsp.infer_us);
		}
		pos += scnprintf(np->tcn_last_json + pos,
				 sizeof(np->tcn_last_json) - pos, "}}\n");
		np->tcn_last_json_len = (size_t)pos;
	}

	mutex_unlock(&np->tcn_io_lock);
	kfree(outs);
	kfree(buf);
	return count;
}

static const struct proc_ops npu_tcn_infer_proc_ops = {
	.proc_read  = npu_tcn_infer_read,
	.proc_write = npu_tcn_infer_write,
	.proc_lseek = noop_llseek,
};

static int npu_hw_proc_show(struct seq_file *m, void *v)
{
	struct airoha_npu *np = m->private;
	u32 cpu_mhz, sram_total_kb, l2c_sram_kb, hw_caps;
	u32 std_mbox_rx, ppe_cmds, wfo_ver, wfo_magic;
	u32 main_sram_kb, dsram_kb = 32U;
	const char *prof_name;

	if (!np || !np->shared) {
		seq_puts(m, "online=0\n");
		return 0;
	}

	cpu_mhz = ioread32(np->shared + NPU_SHMEM_OFF_CPU_MHZ);
	sram_total_kb = ioread32(np->shared + NPU_SHMEM_OFF_SRAM_TOTAL_KB);
	l2c_sram_kb = ioread32(np->shared + NPU_SHMEM_OFF_L2C_SRAM_KB);
	hw_caps = ioread32(np->shared + NPU_SHMEM_OFF_HW_CAPS);
	std_mbox_rx = ioread32(np->shared + NPU_SHMEM_OFF_STD_MBOX_RX);
	ppe_cmds = ioread32(np->shared + NPU_SHMEM_OFF_PPE_COMPAT_CMDS);
	wfo_ver = ioread32(np->shared + NPU_SHMEM_OFF_WFO_COMPAT_VER);

	main_sram_kb = (u32)(np->info.l2_size >> 10);
	if (sram_total_kb == 0U)
		sram_total_kb = main_sram_kb + l2c_sram_kb + dsram_kb;

	if (np->wifi_profile == 0U)
		prof_name = "nowifi";
	else if (np->wifi_profile == 1U)
		prof_name = (hw_caps & NPU_HWCAP_MT7996_WFO) ?
			    "mt7996" : "eagle";
	else if (np->wifi_profile == 2U)
		prof_name = "mt7992";
	else
		prof_name = "custom";

	seq_printf(m, "online=%u\n", npu_hart0_ready(np) ? 1U : 0U);
	seq_printf(m, "chip_family=0x%04x\n", np->chip_family);
	seq_printf(m, "chip_rev=%u\n", np->chip_revision);
	seq_printf(m, "active_harts=%u\n", np->info.active_harts);
	seq_printf(m, "firmware_bytes=%u\n", np->fw_bytes);
	seq_printf(m, "wifi_profile=%u\n", np->wifi_profile);
	seq_printf(m, "wifi_profile_name=%s\n", prof_name);
	seq_printf(m, "cpu_mhz=%u\n", cpu_mhz);
	seq_printf(m, "sram_total_kb=%u\n", sram_total_kb);
	seq_printf(m, "main_sram_kb=%u\n", main_sram_kb);
	seq_printf(m, "l2c_sram_kb=%u\n", l2c_sram_kb);
	seq_printf(m, "dsram_kb=%u\n", dsram_kb);
	seq_printf(m, "hw_caps=0x%08x\n", hw_caps);
	seq_printf(m, "cap_l2c_sram=%u\n", !!(hw_caps & NPU_HWCAP_L2C_SRAM));
	seq_printf(m, "cap_gdma=%u\n", !!(hw_caps & NPU_HWCAP_GDMA));
	seq_printf(m, "cap_hw_mutex_v2=%u\n", !!(hw_caps & NPU_HWCAP_HW_MUTEX_V2));
	seq_printf(m, "cap_dual_abi=%u\n", !!(hw_caps & NPU_HWCAP_DUAL_ABI));
	seq_printf(m, "cap_ppe_compat=%u\n", !!(hw_caps & NPU_HWCAP_PPE_COMPAT));
	seq_printf(m, "cap_mt7996_wfo=%u\n", !!(hw_caps & NPU_HWCAP_MT7996_WFO));
	seq_printf(m, "cap_sched_pool=%u\n", !!(hw_caps & NPU_HWCAP_SCHED_POOL));
	seq_printf(m, "cap_tcn_q16=%u\n", !!(hw_caps & NPU_HWCAP_TCN_Q16));
	seq_printf(m, "std_mbox_rx_cnt=%u\n", std_mbox_rx);
	seq_printf(m, "ppe_compat_cmds=%u\n", ppe_cmds);
	seq_printf(m, "wfo_compat_ver=%u\n", wfo_ver);
	/*
	 * Hart 0 is the mandatory supervisor; on AN758x stepping, BOOT_TRIGGER=2
	 * only wakes Hart 1 reliably after hard power-off (use role=off for 2..7).
	 */
	seq_puts(m, "power_off_safe_mask=0x02\n");

	wfo_magic = ioread32(np->shared + NPU_SHMEM_OFF_WFO_CTRL);
	if (wfo_magic == NPU_WFO_MT7996_TELEM_MAGIC) {
		void __iomem *wb = np->shared + NPU_SHMEM_OFF_WFO_CTRL;
		u32 sf = ioread32(wb + 0x0cU);

		seq_puts(m, "wfo_present=1\n");
		seq_printf(m, "wfo_ver=%u\n", ioread32(wb + 0x04U));
		seq_printf(m, "wfo_state_flags=0x%02x\n", sf);
		seq_printf(m, "wfo_sram_ready=%u\n", !!(sf & BIT(0)));
		seq_printf(m, "wfo_rro_active=%u\n", !!(sf & BIT(1)));
		seq_printf(m, "wfo_tx_active=%u\n", !!(sf & BIT(2)));
		seq_printf(m, "wfo_slow_active=%u\n", !!(sf & BIT(3)));
		seq_printf(m, "wfo_txdone_active=%u\n", !!(sf & BIT(4)));
		seq_printf(m, "wfo_stop_req=%u\n", !!(sf & BIT(5)));
		seq_printf(m, "wfo_rx_buf_free=%u\n", ioread32(wb + 0x10U));
		seq_printf(m, "wfo_rx_buf_total=%u\n", ioread32(wb + 0x14U));
		seq_printf(m, "wfo_tx_buf_free=%u\n", ioread32(wb + 0x18U));
		seq_printf(m, "wfo_tx_buf_total=%u\n", ioread32(wb + 0x1cU));
		seq_printf(m, "wfo_pg_buf_free=%u\n", ioread32(wb + 0x20U));
		seq_printf(m, "wfo_pg_buf_total=%u\n", ioread32(wb + 0x24U));
		seq_printf(m, "wfo_rro_ind_cmds=%u\n", ioread32(wb + 0x28U));
		seq_printf(m, "wfo_rro_msdus_fast=%u\n", ioread32(wb + 0x2cU));
		seq_printf(m, "wfo_rro_msdus_slow=%u\n", ioread32(wb + 0x30U));
		seq_printf(m, "wfo_rro_ack_sn=%u\n", ioread32(wb + 0x34U));
		seq_printf(m, "wfo_tdma_tx_enq=%u\n", ioread32(wb + 0x38U));
		seq_printf(m, "wfo_tdma_fast_free=%u\n", ioread32(wb + 0x3cU));
		seq_printf(m, "wfo_tdma_ppe_miss=%u\n", ioread32(wb + 0x40U));
		seq_printf(m, "wfo_tdma_rx_pkts=%u\n", ioread32(wb + 0x44U));
		seq_printf(m, "wfo_tx_fast_pkts=%u\n", ioread32(wb + 0x48U));
		seq_printf(m, "wfo_tx_slow_pkts=%u\n", ioread32(wb + 0x4cU));
		seq_printf(m, "wfo_txfree_events=%u\n", ioread32(wb + 0x50U));
		seq_printf(m, "wfo_txfree_tokens=%u\n", ioread32(wb + 0x54U));
		seq_printf(m, "wfo_hadpt_tx_pkts=%u\n", ioread32(wb + 0x58U));
		seq_printf(m, "wfo_hadpt_rx_pkts=%u\n", ioread32(wb + 0x5cU));
		seq_printf(m, "wfo_pool_rx_fail=%u\n", ioread32(wb + 0x60U));
		seq_printf(m, "wfo_pool_tx_fail=%u\n", ioread32(wb + 0x64U));
		seq_printf(m, "wfo_pool_pg_fail=%u\n", ioread32(wb + 0x68U));
		seq_printf(m, "wfo_mbox_cmds=%u\n", ioread32(wb + 0x6cU));
	} else {
		seq_puts(m, "wfo_present=0\n");
	}
	return 0;
}

static int npu_hw_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, npu_hw_proc_show, pde_data(inode));
}

static const struct proc_ops npu_hw_proc_ops = {
	.proc_open    = npu_hw_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static void npu_proc_init(struct airoha_npu *np)
{
	np->proc_dir = proc_mkdir("airoha_npu", NULL);
	if (!np->proc_dir) {
		dev_warn(np->dev, "failed to create /proc/airoha_npu\n");
		return;
	}
	proc_create_data("hw", 0444, np->proc_dir, &npu_hw_proc_ops, np);
	proc_create_data("sched", 0644, np->proc_dir, &npu_sched_proc_ops, np);
	proc_create_data("tcn", 0644, np->proc_dir, &npu_tcn_proc_ops, np);
	proc_create_data("tcn_infer", 0644, np->proc_dir,
			 &npu_tcn_infer_proc_ops, np);
	proc_create_data("wlan_mbox", 0644, np->proc_dir,
			 &npu_wlan_mbox_proc_ops, np);
}

static void npu_proc_exit(struct airoha_npu *np)
{
	if (np->proc_dir) {
		proc_remove(np->proc_dir);
		np->proc_dir = NULL;
	}
}

static int npu_probe(struct platform_device *pdev)
{
	const struct npu_soc_info *info;
	struct airoha_npu *np;
	unsigned int i;
	int ret;

	info = of_device_get_match_data(&pdev->dev);
	if (!info)
		info = &npu_info_7581;

	np = devm_kzalloc(&pdev->dev, sizeof(*np), GFP_KERNEL);
	if (!np)
		return -ENOMEM;
	np->dev = &pdev->dev;
	np->info = *info;
	if (active_harts)
		np->info.active_harts = min_t(unsigned int, active_harts,
					      AIROHA_NPU_MAX_HARTS);
	np->wdt_miss_limit = NPU_DEFAULT_MISS_LIMIT;

	mutex_init(&np->lock);
	mutex_init(&np->tcn_io_lock);
	for (i = 0; i < AIROHA_NPU_MAX_HARTS; i++)
		mutex_init(&np->mbox_lock[i]);
	spin_lock_init(&np->slot_lock);
	bitmap_zero(np->slot_used, NPU_SLOT_COUNT);
	/* slots 0..7 are the static MBQ8 per-hart notification mailboxes */
	bitmap_set(np->slot_used, 0, NPU_NOTIFY_SLOTS);
	INIT_DELAYED_WORK(&np->wdt_work, npu_wdt_work);

	ret = dma_set_mask_and_coherent(np->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	np->slots = dma_alloc_coherent(np->dev,
				       NPU_SLOT_COUNT * NPU_SLOT_SIZE,
				       &np->slots_dma, GFP_KERNEL);
	if (!np->slots)
		return -ENOMEM;
	if (!IS_ALIGNED(np->slots_dma, AIROHA_NPU_MBOX_SLOT_ALIGN)) {
		dma_free_coherent(np->dev, NPU_SLOT_COUNT * NPU_SLOT_SIZE,
				  np->slots, np->slots_dma);
		return -ENOMEM;
	}

	ret = npu_map_pages(np, pdev);
	if (ret)
		goto err_slots;

	/*
	 * Always ungate chip-SCU NPU clocks and cluster SRAM banks before
	 * touching any NPU mailbox or shared SRAM MMIO (required on re-bind
	 * after npu_remove() gated them).
	 */
	np->clocks_gated = true;
	npu_clock_gate(np, false);

	/* Mute the RV32 direct UART (CR_NPU_MIB21) before booting the firmware. */
	iowrite32(1, np->mbox + AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_UART_MUTE));

	/*
	 * The AN758x boot path needs the same memory-window MIB setup as the
	 * vendor SDK/mainline driver before the first hart is released:
	 * MIB10 is the NPU DRAM scratch area and MIB11 is the L2C SRAM size.
	 * Without them the first hart fetches from an unmapped L2 window and
	 * never publishes the ready magic.
	 */
	iowrite32(lower_32_bits(np->fw_phys + 0x200000U),
		  np->mbox + AIROHA_NPU_MIB_REG(10));
	iowrite32(0x40000U, np->mbox + AIROHA_NPU_MIB_REG(11));
	iowrite32(0U, np->mbox + AIROHA_NPU_MIB_REG(12));

	/*
	 * r23: the MT7996 WFDMA engines are PCIe bus masters and cannot reach
	 * NPU main SRAM (silicon-proven: first RX completion -> AER CmpltTO ->
	 * WM MCU death).  Publish the PA of the DTS "wfo-main" reserved region
	 * to the firmware via MIB16 before the first hart is released; the FW
	 * moves the whole WFO main region (rings, TXD_FAST, TX_BUFID) there.
	 * An absent region leaves MIB16 at 0: FW keeps the legacy placement.
	 */
	{
		struct resource wfo_res;
		u32 pa = wfo_main_pa_override;

		if (pa == 0xffffffffU) {
			if (!of_reserved_mem_region_to_resource_byname(np->dev->of_node,
								       "wfo-main",
								       &wfo_res))
				/* Publish the FE/PCIe bus view (DRAM at
				 * PA - 0x80000000): silicon-proven r24, the
				 * raw PA leaves the WFDMA engines unmapped
				 * and the BSS never starts. */
				pa = lower_32_bits(wfo_res.start) - 0x80000000U;
			else
				pa = 0;
		}
		dev_info(np->dev, "wfo-main ring PA 0x%08x (param 0x%08x)\n",
			 pa, wfo_main_pa_override);
		iowrite32(pa,
			  np->mbox + AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_WFO_MAIN));
	}
	wmb();

	ret = npu_load_firmware(np);
	if (ret)
		goto err_slots;

	mutex_lock(&np->lock);
	npu_boot_hart0_locked(np);
	if (!np->harts[0].online) {
		mutex_unlock(&np->lock);
		ret = -ETIMEDOUT;
		goto err_stop_harts;
	}
	npu_wake_slaves_locked(np);
	mutex_unlock(&np->lock);

	usleep_range(2000, 3000);
	for (i = 0; i < np->info.active_harts; i++) {
		u32 role = ioread32(np->shared + 0x80U + (i << 2));

		if (role > AIROHA_NPU_ROLE_MAX)
			role = (i == 0) ? AIROHA_NPU_ROLE_SUPERVISOR :
					  AIROHA_NPU_ROLE_OFF;
		if (i == 0 && role == AIROHA_NPU_ROLE_OFF)
			role = AIROHA_NPU_ROLE_SUPERVISOR;
		np->harts[i].role = (u8)role;
	}

	platform_set_drvdata(pdev, np);
	WRITE_ONCE(g_npu, np);
	ret = genl_register_family(&airoha_npu_genl_family);
	if (ret)
		goto err_global;
	mutex_lock(&npu_family_lock);
	if (!soc_family_registered) {
		ret = genl_register_family(&airoha_soc_genl_family);
		if (ret) {
			mutex_unlock(&npu_family_lock);
			goto err_npu_family;
		}
		soc_family_registered = true;
	}
	mutex_unlock(&npu_family_lock);

	/* All work, locks and state are initialised: arm the IRQ last. */
	np->irq = platform_get_irq_optional(pdev, 0);
	if (np->irq > 0) {
		ret = devm_request_irq(np->dev, np->irq, npu_mbox_irq,
				       IRQF_SHARED, "airoha-npu-mbox", np);
		if (ret) {
			dev_warn(np->dev,
				 "mailbox IRQ %d unavailable (%d); polling only\n",
				 np->irq, ret);
			np->irq = 0;
		}
	}

	schedule_delayed_work(&np->wdt_work, HZ);
	npu_proc_init(np);
	dev_info(np->dev,
		 "OpenNPU host driver: %u harts, fw %u bytes, slot pool %u x %u\n",
		 np->info.active_harts, np->fw_bytes, NPU_SLOT_COUNT,
		 NPU_SLOT_SIZE);
	(void)i;
	return 0;

err_npu_family:
	genl_unregister_family(&airoha_npu_genl_family);
err_global:
	WRITE_ONCE(g_npu, NULL);
err_stop_harts:
	mutex_lock(&np->lock);
	iowrite32(0U, np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
	wmb();
	iowrite32(0x2U, np->cluster + AIROHA_NPU_BOOT_TRIGGER_REG);
	if (!np->clocks_gated)
		npu_clock_gate(np, true);
	mutex_unlock(&np->lock);
err_slots:
	dma_free_coherent(np->dev, NPU_SLOT_COUNT * NPU_SLOT_SIZE,
			  np->slots, np->slots_dma);
	return ret;
}

static void npu_remove(struct platform_device *pdev)
{
	struct airoha_npu *np = platform_get_drvdata(pdev);
	unsigned int i;

	if (!np)
		return;
	WRITE_ONCE(g_npu, NULL);
	npu_proc_exit(np);
	cancel_delayed_work_sync(&np->wdt_work);
	if (np->irq > 0)
		devm_free_irq(np->dev, np->irq, np);
	mutex_lock(&np->lock);
	iowrite32(0U, np->cluster + AIROHA_NPU_BOOT_CONFIG_REG);
	wmb();
	iowrite32(0x2U, np->cluster + AIROHA_NPU_BOOT_TRIGGER_REG);
	if (!np->clocks_gated)
		npu_clock_gate(np, true);
	mutex_unlock(&np->lock);

	genl_unregister_family(&airoha_npu_genl_family);
	for (i = 0; i < AIROHA_NPU_MAX_HARTS; i++)
		mutex_destroy(&np->mbox_lock[i]);
	mutex_destroy(&np->tcn_io_lock);
	mutex_destroy(&np->lock);
	dma_free_coherent(np->dev, NPU_SLOT_COUNT * NPU_SLOT_SIZE,
			  np->slots, np->slots_dma);
}

static const struct of_device_id npu_of_match[] = {
	{ .compatible = "airoha,an7581-npu", .data = &npu_info_7581 },
	{ .compatible = "airoha,en7583-npu", .data = &npu_info_7583 },
	{ .compatible = "airoha,en7552-npu", .data = &npu_info_7552 },
	{ .compatible = "airoha,an7552-npu", .data = &npu_info_7552 },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, npu_of_match);

static struct platform_driver npu_driver = {
	.probe = npu_probe,
	.remove = npu_remove,
	.driver = {
		.name = "airoha-npu-clean",
		.of_match_table = npu_of_match,
	},
};

extern int airoha_npu_wfo_compat_register(void);
extern void airoha_npu_wfo_compat_unregister(void);

static int __init npu_mod_init(void)
{
	int ret;

	mutex_lock(&npu_family_lock);
	if (!soc_family_registered) {
		ret = genl_register_family(&airoha_soc_genl_family);
		if (ret) {
			mutex_unlock(&npu_family_lock);
			return ret;
		}
		soc_family_registered = true;
	}
	mutex_unlock(&npu_family_lock);

	ret = platform_driver_register(&npu_driver);
	if (ret) {
		mutex_lock(&npu_family_lock);
		if (soc_family_registered) {
			genl_unregister_family(&airoha_soc_genl_family);
			soc_family_registered = false;
		}
		mutex_unlock(&npu_family_lock);
		return ret;
	}
	airoha_npu_wfo_compat_register();
	return 0;
}

static void __exit npu_mod_exit(void)
{
	airoha_npu_wfo_compat_unregister();
	platform_driver_unregister(&npu_driver);
	mutex_lock(&npu_family_lock);
	if (soc_family_registered) {
		genl_unregister_family(&airoha_soc_genl_family);
		soc_family_registered = false;
	}
	mutex_unlock(&npu_family_lock);
}

module_init(npu_mod_init);
module_exit(npu_mod_exit);

MODULE_FIRMWARE("airoha/npu_rv32.bin");
MODULE_FIRMWARE("airoha/npu_data.bin");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Airoha OpenNPU multi-hart host driver");
