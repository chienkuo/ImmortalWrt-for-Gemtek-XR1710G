/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room mainline Linux NPU_FUNC_PPE (func_id = 5, Bit 5 == 0) handler.
 *
 * Compatible with upstream drivers/net/ethernet/airoha/airoha_npu.c:
 *  - PPE_FUNC_SET_WAIT_HWNAT_INIT / DEINIT
 *  - PPE_FUNC_SET_WAIT_API:
 *      0: PPE2_SRAM_SET_ENTRY (80B -> 0x1fb51f20..0x1fb51f6c)
 *      1: PPE_SRAM_SET_ENTRY  (80B -> 0x1fb50f20..0x1fb50f6c)
 *      2: PPE_SRAM_SET_VAL    (commit hash to 0x1fb50f1c / 0x1fb51f1c)
 *      3: PPE_SRAM_RESET_VAL  (zero all 16,384 PPE1+PPE2 SRAM FOE slots)
 *  - PPE_FUNC_SET_WAIT_FLOW_STATS_SETUP (returns valid ioremap target)
 */
#include "npu_ppe_compat.h"
#include "airoha_soc_map.h"
#include "npu_app.h"
#include "npu_hw_an7581.h"

#ifdef __riscv
#include "npu_internal.h"
#endif

static struct npu_ppe_compat_state g_ppe_state;

#ifdef NPU_PPE_HOST_TEST
static const struct npu_ppe_host_ops *g_ppe_host_ops;

void npu_ppe_compat_set_host_ops(const struct npu_ppe_host_ops *ops)
{
    g_ppe_host_ops = ops;
}
#endif

static inline uint32_t ppe_r32(uint32_t addr)
{
#ifdef NPU_PPE_HOST_TEST
    if (g_ppe_host_ops && g_ppe_host_ops->mmio_r32)
        return g_ppe_host_ops->mmio_r32(addr);
    return 0u;
#else
    return *(volatile uint32_t *)(uintptr_t)addr;
#endif
}

static inline void ppe_w32(uint32_t addr, uint32_t val)
{
#ifdef NPU_PPE_HOST_TEST
    if (g_ppe_host_ops && g_ppe_host_ops->mmio_w32)
        g_ppe_host_ops->mmio_w32(addr, val);
#else
    *(volatile uint32_t *)(uintptr_t)addr = val;
#endif
}

static inline const uint32_t *ppe_dma_words(uint32_t paddr)
{
#ifdef NPU_PPE_HOST_TEST
    if (g_ppe_host_ops && g_ppe_host_ops->dma_ptr)
        return (const uint32_t *)g_ppe_host_ops->dma_ptr(paddr);
    return (const uint32_t *)0;
#else
    return (const uint32_t *)(uintptr_t)npu_phys_to_uncached(paddr);
#endif
}

static int ppe_sram_commit(uint32_t entry_idx)
{
    uint32_t ctrl_reg;
    uint32_t local_idx;
    uint32_t spins = 200000u;

    if (entry_idx >= NPU_PPE_SRAM_TOTAL)
        return NPU_RPC_FAIL;
    if (entry_idx < NPU_PPE_SRAM_PER_PPE) {
        ctrl_reg = (uint32_t)AIROHA_FE_PPE1_SRAM_CTRL;
        local_idx = entry_idx;
    } else {
        ctrl_reg = (uint32_t)AIROHA_FE_PPE2_SRAM_CTRL;
        local_idx = entry_idx - NPU_PPE_SRAM_PER_PPE;
    }

    ppe_w32(ctrl_reg, (local_idx << 8) | 0x3u);
    while ((ppe_r32(ctrl_reg) & 0x80000000u) != 0u) {
        if (--spins == 0u)
            return NPU_RPC_FAIL;
    }
    return NPU_RPC_OK;
}

static int ppe_sram_write_entry(uint32_t data_base, uint32_t src_paddr,
                                uint32_t size)
{
    const uint32_t *src;
    uint32_t i;

    if (size != NPU_PPE_FOE_ENTRY_BYTES || src_paddr == 0u ||
        (src_paddr & 3u) != 0u)
        return NPU_RPC_FAIL;
    src = ppe_dma_words(src_paddr);
    if (!src)
        return NPU_RPC_FAIL;

    for (i = 0u; i < NPU_PPE_FOE_ENTRY_WORDS; i++)
        ppe_w32(data_base + (i << 2), src[i]);
    g_ppe_state.sram_writes++;
    return NPU_RPC_OK;
}

static int ppe_sram_reset_all(uint32_t num_entries)
{
    uint32_t i;
    uint32_t limit = num_entries;

    if (limit == 0u || limit > NPU_PPE_SRAM_TOTAL)
        return NPU_RPC_FAIL;

    for (i = 0u; i < NPU_PPE_FOE_ENTRY_WORDS; i++) {
        ppe_w32((uint32_t)AIROHA_FE_PPE1_SRAM_DATA + (i << 2), 0u);
        ppe_w32((uint32_t)AIROHA_FE_PPE2_SRAM_DATA + (i << 2), 0u);
    }
    for (i = 0u; i < limit; i++) {
        if (ppe_sram_commit(i) != NPU_RPC_OK)
            return NPU_RPC_FAIL;
    }
    g_ppe_state.sram_resets++;
    return NPU_RPC_OK;
}

static int ppe_handle_api(const struct npu_ppe_mbox_data *msg)
{
    switch (msg->set_info.func_id) {
    case NPU_PPE_API_PPE2_SRAM_SET_ENTRY:
        return ppe_sram_write_entry((uint32_t)AIROHA_FE_PPE2_SRAM_DATA,
                                    msg->set_info.data, msg->set_info.size);
    case NPU_PPE_API_PPE1_SRAM_SET_ENTRY:
        return ppe_sram_write_entry((uint32_t)AIROHA_FE_PPE1_SRAM_DATA,
                                    msg->set_info.data, msg->set_info.size);
    case NPU_PPE_API_SRAM_SET_VAL:
        if (msg->set_info.size != 4u)
            return NPU_RPC_FAIL;
        g_ppe_state.sram_commits++;
        return ppe_sram_commit(msg->set_info.data);
    case NPU_PPE_API_SRAM_RESET_VAL:
        return ppe_sram_reset_all(msg->set_info.size);
    default:
        return NPU_RPC_FAIL;
    }
}

int npu_ppe_compat_mbox(void *buf, uint16_t len)
{
    struct npu_ppe_mbox_data *msg = (struct npu_ppe_mbox_data *)buf;

    if (!msg || len < 16u)
        return NPU_RPC_FAIL;
    if (msg->func_type != NPU_OP_SET)
        return NPU_RPC_FAIL;

    switch (msg->func_id) {
    case NPU_PPE_FUNC_HWNAT_INIT:
        g_ppe_state.initialized = 1u;
        g_ppe_state.ppe_type = msg->init_info.ppe_type;
        g_ppe_state.wan_mode = msg->init_info.wan_mode;
        g_ppe_state.wan_sel = msg->init_info.wan_sel;
        return NPU_RPC_OK;

    case NPU_PPE_FUNC_HWNAT_DEINIT:
        g_ppe_state.initialized = 0u;
        return NPU_RPC_OK;

    case NPU_PPE_FUNC_API:
        if (len < 20u)
            return NPU_RPC_FAIL;
        return ppe_handle_api(msg);

    case NPU_PPE_FUNC_FLOW_STATS_SETUP:
        g_ppe_state.foe_stats_addr = msg->stats_info.foe_stats_addr;
        /* Echo caller DMA buffer or reserved SRAM tail for valid ioremap(). */
        if (msg->stats_info.foe_stats_addr != 0u)
            msg->stats_info.npu_stats_addr = msg->stats_info.foe_stats_addr;
        else
            msg->stats_info.npu_stats_addr =
                (uint32_t)(AIROHA_NPU_L2_SRAM_BASE + 0x00074000u);
        g_ppe_state.npu_stats_addr = msg->stats_info.npu_stats_addr;
        return NPU_RPC_OK;

    default:
        return NPU_RPC_FAIL;
    }
}

const struct npu_ppe_compat_state *npu_ppe_compat_get_state(void)
{
    return &g_ppe_state;
}
