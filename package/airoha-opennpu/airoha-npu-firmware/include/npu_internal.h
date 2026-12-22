/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * OpenNPU microkernel internal header: MMIO helpers, cycle counter, fences,
 * and D-cache line maintenance (raw CSR encodings remain silicon-unverified).
 */
#ifndef NPU_INTERNAL_H
#define NPU_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include "airoha_soc_map.h"
#include "airoha_npu_mbox.h"
#include "npu_app.h"
#include "npu_shared.h"

#define NPU_HOT __attribute__((section(".text.hot")))
#define NPU_CACHE_LINE 64u /* Verified AN7581 RV32 D-cache line size */
#define NPU_DEFAULT_CPU_MHZ 800u
/*
 * Host DMA buffer address translation for AN7581 RV32 bus view:
 *  - Host DRAM [0x80000000..0xBFFFFFFF] -> uncached alias [0x40000000..0x7FFFFFFF]
 *  - Shared/Main SRAM [0x1E800000..0x1E90FFFF] -> NPU bus [0x3E800000..0x3E90FFFF]
 */
static inline uintptr_t npu_host_dma_xlat(uint32_t pa)
{
#ifdef __riscv
    if (pa >= 0x80000000u)
        return (uintptr_t)((pa & 0x3FFFFFFFu) | 0x40000000u);
    if (pa >= 0x1E800000u && pa < 0x1E910000u)
        return (uintptr_t)(pa | 0x20000000u);
#endif
    return (uintptr_t)pa;
}
#ifndef NPU_HOST_DMA_XLAT
#define NPU_HOST_DMA_XLAT(a) npu_host_dma_xlat((uint32_t)(a))
#endif

static inline uint32_t npu_mmio_r32(uintptr_t addr)
{
    return *(volatile uint32_t *)addr;
}

static inline void npu_mmio_w32(uintptr_t addr, uint32_t val)
{
    *(volatile uint32_t *)addr = val;
}

static inline uint32_t npu_hartid(void)
{
    uint32_t id;

    __asm__ volatile("csrr %0, mhartid" : "=r"(id));
    return id & 7u;
}

static inline uint32_t npu_rdmcycle(void)
{
    uint32_t v;

    __asm__ volatile("csrr %0, mcycle" : "=r"(v));
    return v;
}

static inline uint64_t npu_rdmcycle64(void)
{
    uint32_t hi, lo, hi2;

    do {
        __asm__ volatile("csrr %0, mcycleh" : "=r"(hi));
        __asm__ volatile("csrr %0, mcycle" : "=r"(lo));
        __asm__ volatile("csrr %0, mcycleh" : "=r"(hi2));
    } while (hi != hi2);
    return ((uint64_t)hi << 32) | lo;
}

static inline void npu_fence_r_rw(void)
{
    __asm__ volatile("fence r, rw" ::: "memory");
}

static inline void npu_fence_rw_w(void)
{
    __asm__ volatile("fence rw, w" ::: "memory");
}

static inline void npu_fence_rw_io(void)
{
    __asm__ volatile("fence rw, io" ::: "memory");
}

static inline void npu_fence_rw_rw(void)
{
    __asm__ volatile("fence rw, rw" ::: "memory");
}

/*
 * Verified Andes V5 D-cache line maintenance (64-byte stride; rs1 = t0 / x5):
 *   0xFC028073  dcache.civa t0 (clean+writeback then invalidate)
 *   0xFC228073  dcache.iva  t0 (invalidate; dirty data discarded)
 */
static inline void npu_dcache_inv_line(uintptr_t addr)
{
    register uintptr_t __a __asm__("t0") = addr;
    __asm__ volatile(".word 0xFC228073" : : "r"(__a) : "memory");
}

static inline void npu_dcache_clean_inv_line(uintptr_t addr)
{
    register uintptr_t __a __asm__("t0") = addr;
    __asm__ volatile(".word 0xFC028073" : : "r"(__a) : "memory");
}

static inline void npu_dcache_inv_range(uintptr_t addr, size_t len)
{
    uintptr_t p, end;

    /* Uncached DRAM alias (0x40000000..0x7FFFFFFF) bypasses RV32 D-cache. */
    if (addr >= 0x40000000u && addr < 0x80000000u) {
        npu_fence_r_rw();
        return;
    }
    p = addr & ~(uintptr_t)(NPU_CACHE_LINE - 1u);
    end = (addr + len + NPU_CACHE_LINE - 1u) & ~(uintptr_t)(NPU_CACHE_LINE - 1u);

    for (; p < end; p += NPU_CACHE_LINE)
        npu_dcache_inv_line(p);
}

static inline void npu_dcache_clean_inv_range(uintptr_t addr, size_t len)
{
    uintptr_t p, end;

    if (addr >= 0x40000000u && addr < 0x80000000u) {
        npu_fence_rw_io();
        return;
    }
    p = addr & ~(uintptr_t)(NPU_CACHE_LINE - 1u);
    end = (addr + len + NPU_CACHE_LINE - 1u) & ~(uintptr_t)(NPU_CACHE_LINE - 1u);

    for (; p < end; p += NPU_CACHE_LINE)
        npu_dcache_clean_inv_line(p);
}

/* npu_util.c */
void *memset(void *dst, int c, size_t n);
void *memcpy(void *dst, const void *src, size_t n);
size_t strlen(const char *s);
int npu_printf(const char *fmt, ...);
void npu_putc_raw(char c);
uint32_t npu_now_us(void);
uint32_t npu_cpu_mhz(void);
void npu_set_cpu_mhz(uint32_t mhz);
int npu_uart_muted(void);

/* npu_core.c */
extern struct npu_shared npu_sh;
uint32_t npu_active_harts(void);
void npu_rebind_hart_role(uint32_t hart, uint32_t role);
void npu_rebind_hart_role_mask(uint32_t hart, uint32_t role_mask);
void npu_hart_mark_busy(uint32_t hart_id);

/* app_notify.c: MFUNC_NOTIFY handler reachable from every hart. */
int npu_notify_handle(uint32_t hart_id, void *payload, uint16_t len);

/* app_tcn.c: MFUNC_TCN pure-integer Q16/Q15 1D-TCN inference & SGD engine. */
void npu_tcn_app_init(void);
int  npu_tcn_handle_mbox(uint32_t hart_id, void *payload, uint16_t len);

/* Dual-ABI mainline Linux (Bit 5 == 0) compat & WFO pipeline hooks. */
int  npu_ppe_compat_mbox(void *buf, uint16_t len);
int  npu_compat_wifi_mbox(void *buf, uint16_t len);
void npu_wfo_hw_boot_init(void);
int  npu_wfo_hw_poll_hart(uint32_t hart_id);
int  npu_wfo_hw_owns_hostadpt(void);
void npu_wfo_hw_publish_telem(void *wfo_ctrl_dst);
uint32_t npu_wfo_hw_compat_ver(void);

#endif /* NPU_INTERNAL_H */
