/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room AN7581 NPU hardware primitives:
 *  - 256 KiB L2C-as-SRAM enable (0x1ec0f200 = 1 -> 0x3e880000..0x3e8bffff)
 *  - Hardware GDMA memory copy engine (0x1fb30000, 16B stride, +0x204 W1C)
 *  - SCU NPU PLL clock frequency detector (0x1fa201fc)
 *  - NPU cached/uncached DRAM & SRAM physical address translators
 */
#ifndef NPU_HW_AN7581_H
#define NPU_HW_AN7581_H

#include <stdint.h>
#include <stddef.h>
#include "airoha_soc_map.h"

#define NPU_GDMA_CH_CTRL_RUN   0x00000023u /* enable + burst + inc-src + inc-dst */
#define NPU_GDMA_POLL_MAX      200000u

static inline uint32_t npu_phys_to_uncached(uint32_t pa)
{
    return (pa & 0x3FFFFFFFu) | (uint32_t)AIROHA_NPU_RV32_DRAM_UNCACHED;
}

static inline uint32_t npu_phys_to_cached(uint32_t pa)
{
    return (pa & 0x3FFFFFFFu) | (uint32_t)AIROHA_NPU_RV32_DRAM_CACHED;
}

static inline uint32_t npu_sram_to_dma_phys(uint32_t va)
{
    return va & 0x1FFFFFFFu;
}

static inline uint32_t npu_dma_phys_to_sram(uint32_t pa)
{
    return (pa & 0x1FFFFFFFu) | 0x20000000u;
}

#ifdef __riscv

static inline uint32_t npu_detect_pll_mhz(void)
{
    static const uint16_t pll_tbl[4] = { 800u, 750u, 720u, 600u };
    uint32_t v = *(volatile uint32_t *)(AIROHA_CHIP_SCU_BASE +
                                        AIROHA_CHIP_SCU_NPU_PLL_REG);
    uint32_t base = pll_tbl[(v >> 8) & 3u];
    uint32_t div = (v & 7u) + 1u;
    uint32_t mhz = base / div;

    return (mhz >= 50u && mhz <= 1200u) ? mhz : 800u;
}

/*
 * Enable 256 KiB L2C as direct-mapped on-chip SRAM at 0x3e880000..0x3e8bffff
 * and clear it to zero. Must only be invoked by Hart 0 during early boot.
 */
static inline void npu_l2c_sram_enable(void)
{
#if defined(SOC_AN7581)
    volatile uint32_t *p = (volatile uint32_t *)AIROHA_NPU_RV32_L2C_SRAM_BASE;
    uint32_t words = (uint32_t)(AIROHA_NPU_L2C_SRAM_SIZE >> 2);

    *(volatile uint32_t *)AIROHA_NPU_L2C_CTRL_REG = 1u;
    __asm__ volatile("fence rw, io" ::: "memory");
    while (words--)
        *p++ = 0u;
    __asm__ volatile("fence rw, rw" ::: "memory");
#endif
}

/*
 * Synchronous hardware GDMA copy (0x1fb30000 + ch * 16).
 * Operates on 32-bit physical bus addresses (DRAM 0x80000000..0xbfffffff or
 * SRAM 0x1e800000..0x1e90ffff). Returns 0 on success, -1 on timeout/invalid.
 */
static inline int npu_gdma_copy(uint32_t ch, uint32_t src_pa, uint32_t dst_pa,
                                uint32_t len)
{
    uintptr_t ch_base;
    uint32_t mask;
    uint32_t spins = NPU_GDMA_POLL_MAX;

    if (ch >= 16u || len == 0u || len > 0xFFFFu)
        return -1;
    ch_base = (uintptr_t)AIROHA_GDMA_BASE + ((uintptr_t)ch << 4);
    mask = 1u << ch;

    __asm__ volatile("fence rw, io" ::: "memory");
    *(volatile uint32_t *)(ch_base + 0x00u) = src_pa;
    *(volatile uint32_t *)(ch_base + 0x04u) = dst_pa;
    *(volatile uint32_t *)(ch_base + 0x08u) = (len << 16) | NPU_GDMA_CH_CTRL_RUN;
    __asm__ volatile("fence rw, io" ::: "memory");

    while ((*(volatile uint32_t *)AIROHA_GDMA_DONE_STS_REG & mask) == 0u) {
        if (--spins == 0u)
            return -1;
    }
    *(volatile uint32_t *)AIROHA_GDMA_DONE_STS_REG = mask;
    __asm__ volatile("fence rw, io" ::: "memory");
    return 0;
}

#endif /* __riscv */

#endif /* NPU_HW_AN7581_H */
