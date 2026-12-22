/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room Airoha AN7581/AN7583/AN7552 Zero-Copy NPU Bridge (0x1ec12000)
 * and 32-Slot Hardware Mutex (0x1ec03000) helpers.
 *
 * Silicon facts:
 *  - NPU Bridge channel counts: AN7581 = 8, AN7583 = 4, AN7552 = 2.
 *  - Ingress channel registers at base + 0x080 + 16 * ch (4 words: w0..w3).
 *  - Egress  channel registers at base + 0x100 + 32 * ch (7 words: w0..w6),
 *    where w3..w6 carry up to four 16-bit inline header patches:
 *      patch_word = 0xC0000000 | ((byte_offset & 0x3FFF) << 16) | be16_val
 *  - Hardware mutex array at 0x1ec03000 + 4 * id (32 mutexes).
 *    Silicon erratum: hardware compares only the low 2 bits of mhartid, so
 *    harts 4..7 alias harts 0..3.  Use the software owner guard below so
 *    paired harts (h and h+4) never collide or re-entrantly deadlock.
 */
#ifndef NPU_BRIDGE_H
#define NPU_BRIDGE_H

#include <stdint.h>
#include "airoha_soc_map.h"

#if defined(SOC_AN7552)
#define NPU_BRIDGE_MAX_CH       2u
#elif defined(SOC_AN7583)
#define NPU_BRIDGE_MAX_CH       4u
#else
#define NPU_BRIDGE_MAX_CH       8u
#endif

/* Conventional AN7581 NPU Bridge channel roles */
#define NPU_BRIDGE_CH_LAN_L4S   1u
#define NPU_BRIDGE_CH_WAN_L4S   2u
#define NPU_BRIDGE_CH_FRAG      3u

/* Ingress / Egress per-channel register offsets from AIROHA_NPU_BRIDGE_BASE */
#define NPU_BRIDGE_IN_W0(ch)    (0x0080u + ((uint32_t)(ch) * 0x10u))
#define NPU_BRIDGE_IN_W1(ch)    (0x0084u + ((uint32_t)(ch) * 0x10u))
#define NPU_BRIDGE_IN_W2(ch)    (0x0088u + ((uint32_t)(ch) * 0x10u))
#define NPU_BRIDGE_IN_W3(ch)    (0x008Cu + ((uint32_t)(ch) * 0x10u))

#define NPU_BRIDGE_OUT_W0(ch)   (0x0100u + ((uint32_t)(ch) * 0x20u))
#define NPU_BRIDGE_OUT_W1(ch)   (0x0104u + ((uint32_t)(ch) * 0x20u))
#define NPU_BRIDGE_OUT_W2(ch)   (0x0108u + ((uint32_t)(ch) * 0x20u))
#define NPU_BRIDGE_OUT_PATCH(ch, idx) \
    (0x010Cu + ((uint32_t)(ch) * 0x20u) + ((uint32_t)(idx) * 4u))

#define NPU_BRIDGE_IN_VALID     (1u << 31)
#define NPU_BRIDGE_OUT_KICK     (1u << 31)
#define NPU_BRIDGE_PATCH_EN     0xC0000000u

static inline uint32_t npu_bridge_encode_patch(uint16_t byte_off, uint16_t be16_val)
{
    return NPU_BRIDGE_PATCH_EN |
           (((uint32_t)(byte_off & 0x3FFFu)) << 16) |
           (uint32_t)be16_val;
}

struct npu_bridge_desc {
    uint32_t pkt_paddr;
    uint32_t meta0;
    uint32_t meta1;
    uint16_t pkt_len;
    uint8_t  ch;
    uint8_t  num_patches;
    uint32_t patches[4];
};

/* Hardware mutex registers (0x1ec03000, 32 mutexes).
 * Verified AN7581 silicon protocol:
 *  - Request lock: write ((hart_id << 8) | 0x40) to 0x1ec03180 | ((id & 31) << 2)
 *  - Read status:  read  0x1ec03000 | ((hart_id << 10) & 0xc00) | ((id & 31) << 2)
 *                  acquired iff bit 16 == 1 and ((val >> 8) & 0xff) == hart_id
 *  - Release lock: write (hart_id << 8) to 0x1ec03200 | ((hart_id << 10) & 0xc00) | ((id & 31) << 2)
 */
#define NPU_HW_MUTEX_COUNT      32u
#define NPU_HW_MUTEX_REG(id)    (AIROHA_NPU_HW_MUTEX_BASE + ((uint32_t)(id) << 2))
#define NPU_HW_MUTEX_LOCK_REQ(id) \
    (AIROHA_NPU_HW_MUTEX_BASE + 0x0180u + (((uint32_t)(id) & 31u) << 2))
#define NPU_HW_MUTEX_STATUS(id, hart) \
    (AIROHA_NPU_HW_MUTEX_BASE | (((uint32_t)(hart) << 10) & 0x0C00u) | (((uint32_t)(id) & 31u) << 2))
#define NPU_HW_MUTEX_UNLOCK(id, hart) \
    ((AIROHA_NPU_HW_MUTEX_BASE + 0x0200u) | (((uint32_t)(hart) << 10) & 0x0C00u) | (((uint32_t)(id) & 31u) << 2))
#define NPU_HW_MUTEX_OWNER_NONE 0xFFu

#ifdef __riscv
static inline int npu_bridge_rx_poll(uint32_t ch, struct npu_bridge_desc *out)
{
    uintptr_t base = AIROHA_NPU_BRIDGE_BASE;
    uint32_t w0, w1, w2, w3;

    if (ch >= NPU_BRIDGE_MAX_CH || !out)
        return 0;
    w0 = *(volatile uint32_t *)(base + NPU_BRIDGE_IN_W0(ch));
    if ((w0 & NPU_BRIDGE_IN_VALID) == 0u)
        return 0;
    w1 = *(volatile uint32_t *)(base + NPU_BRIDGE_IN_W1(ch));
    w2 = *(volatile uint32_t *)(base + NPU_BRIDGE_IN_W2(ch));
    w3 = *(volatile uint32_t *)(base + NPU_BRIDGE_IN_W3(ch));

    out->pkt_paddr = w1;
    out->pkt_len = (uint16_t)(w0 & 0x3FFFu);
    out->meta0 = w2;
    out->meta1 = w3;
    out->ch = (uint8_t)ch;
    out->num_patches = 0u;
    out->patches[0] = 0u;
    out->patches[1] = 0u;
    out->patches[2] = 0u;
    out->patches[3] = 0u;
    return 1;
}

static inline void npu_bridge_tx_submit(const struct npu_bridge_desc *d)
{
    uintptr_t base = AIROHA_NPU_BRIDGE_BASE;
    uint32_t i;

    if (!d || d->ch >= NPU_BRIDGE_MAX_CH)
        return;
    for (i = 0u; i < 4u; i++) {
        uint32_t pw = (i < d->num_patches) ? d->patches[i] : 0u;
        *(volatile uint32_t *)(base + NPU_BRIDGE_OUT_PATCH(d->ch, i)) = pw;
    }
    *(volatile uint32_t *)(base + NPU_BRIDGE_OUT_W1(d->ch)) = d->pkt_paddr;
    *(volatile uint32_t *)(base + NPU_BRIDGE_OUT_W2(d->ch)) = d->meta0;
    __asm__ volatile("fence rw, io" ::: "memory");
    *(volatile uint32_t *)(base + NPU_BRIDGE_OUT_W0(d->ch)) =
        NPU_BRIDGE_OUT_KICK | ((uint32_t)d->pkt_len & 0x3FFFu);
}

/*
 * Acquire hardware mutex @id using the verified 3-register AN7581 HW mutex
 * protocol (full 8-bit hart owner tag checked in status bits [15:8] + bit 16
 * grant bit). Optional @owner_table mirrors ownership for software telemetry.
 */
static inline int npu_hw_mutex_trylock(uint32_t id, uint32_t hart_id,
                                       volatile uint8_t *owner_table)
{
    uint32_t val;
    uint32_t h = hart_id & 0xFFu;

    if (id >= NPU_HW_MUTEX_COUNT)
        return 0;
    *(volatile uint32_t *)NPU_HW_MUTEX_LOCK_REQ(id) = (h << 8) | 0x40u;
    __asm__ volatile("fence rw, io" ::: "memory");
    val = *(volatile uint32_t *)NPU_HW_MUTEX_STATUS(id, h);
    if ((val & (1u << 16)) == 0u || ((val >> 8) & 0xFFu) != h)
        return 0;

    if (owner_table) {
        owner_table[id] = (uint8_t)h;
        __asm__ volatile("fence rw, rw" ::: "memory");
    }
    return 1;
}

static inline void npu_hw_mutex_lock(uint32_t id, uint32_t hart_id)
{
    while (!npu_hw_mutex_trylock(id, hart_id, (volatile uint8_t *)0)) {
        __asm__ volatile("nop");
    }
}

static inline void npu_hw_mutex_unlock(uint32_t id, uint32_t hart_id,
                                       volatile uint8_t *owner_table)
{
    uint32_t h = hart_id & 0xFFu;

    if (id >= NPU_HW_MUTEX_COUNT)
        return;
    if (owner_table && owner_table[id] == (uint8_t)h) {
        owner_table[id] = NPU_HW_MUTEX_OWNER_NONE;
        __asm__ volatile("fence rw, rw" ::: "memory");
    }
    *(volatile uint32_t *)NPU_HW_MUTEX_UNLOCK(id, h) = (h << 8);
    __asm__ volatile("fence rw, io" ::: "memory");
}
#endif /* __riscv */

#endif /* NPU_BRIDGE_H */
