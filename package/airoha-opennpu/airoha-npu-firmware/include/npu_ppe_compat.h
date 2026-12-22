/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room mainline Linux NPU_FUNC_PPE (func_id = 5, Bit 5 == 0) handler.
 * Implements PPE1/PPE2 indirect 80-byte SRAM FOE entry writes, commits,
 * 16,384-entry SRAM resets, HWNAT init/deinit, and flow-stats setup.
 */
#ifndef NPU_PPE_COMPAT_H
#define NPU_PPE_COMPAT_H

#include <stdint.h>

#define NPU_OP_SET                       1u
#define NPU_OP_SET_NO_WAIT               2u
#define NPU_OP_GET                       3u
#define NPU_OP_GET_NO_WAIT               4u

#define NPU_PPE_FUNC_HWNAT_INIT          1u
#define NPU_PPE_FUNC_HWNAT_DEINIT        2u
#define NPU_PPE_FUNC_API                 3u
#define NPU_PPE_FUNC_FLOW_STATS_SETUP    4u

#define NPU_PPE_API_PPE2_SRAM_SET_ENTRY  0u
#define NPU_PPE_API_PPE1_SRAM_SET_ENTRY  1u
#define NPU_PPE_API_SRAM_SET_VAL         2u
#define NPU_PPE_API_SRAM_RESET_VAL       3u

#define NPU_PPE_FOE_ENTRY_BYTES          80u
#define NPU_PPE_FOE_ENTRY_WORDS          20u
#define NPU_PPE_SRAM_PER_PPE             8192u
#define NPU_PPE_SRAM_TOTAL               16384u

struct npu_ppe_mbox_data {
    uint32_t func_type;
    uint32_t func_id;
    union {
        struct {
            uint8_t  cds;
            uint8_t  xpon_hal_api;
            uint8_t  wan_xsi;
            uint8_t  ct_joyme4;
            uint8_t  max_packet;
            uint8_t  rsv[3];
            uint32_t ppe_type;
            uint32_t wan_mode;
            uint32_t wan_sel;
        } init_info;
        struct {
            uint32_t func_id;
            uint32_t size;
            uint32_t data;
        } set_info;
        struct {
            uint32_t npu_stats_addr;
            uint32_t foe_stats_addr;
        } stats_info;
    };
};

struct npu_ppe_compat_state {
    uint32_t initialized;
    uint32_t ppe_type;
    uint32_t wan_mode;
    uint32_t wan_sel;
    uint32_t foe_stats_addr;
    uint32_t npu_stats_addr;
    uint32_t sram_writes;
    uint32_t sram_commits;
    uint32_t sram_resets;
};

int npu_ppe_compat_mbox(void *buf, uint16_t len);
const struct npu_ppe_compat_state *npu_ppe_compat_get_state(void);

#ifdef NPU_PPE_HOST_TEST
struct npu_ppe_host_ops {
    uint32_t (*mmio_r32)(uint32_t addr);
    void     (*mmio_w32)(uint32_t addr, uint32_t val);
    const void *(*dma_ptr)(uint32_t paddr);
};
void npu_ppe_compat_set_host_ops(const struct npu_ppe_host_ops *ops);
#endif

#endif /* NPU_PPE_COMPAT_H */
