/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * MFUNC_DBA: xPON DBA assistance monitor (hart 3, or hart 0 on AN7552).
 *
 * Verified QDMA1WAN status registers (read-only) from the vendor register
 * headers:
 *   - private/qdma/qdma_wan/qdma_reg_7583.h:334
 *       QDMA_CSR_DBG_LMGR_STATUS(base) = base + 0x10f0
 *     lines 1265-1266: DBG_LMGR_FREE_CNT_MASK = 0x1ffff << 0
 *     (identical offsets/masks in qdma_reg_7580.h:354,1358-1359)
 *   - qdma_reg_7583.h:359
 *       QDMA_CSR_CHNL_QUEUE_EMPTY(base, chnl) = base + 0x1280 + (chnl & 0xfc)
 *     lines 1418-1419: one byte per channel (chnl & 3), bit q = queue q
 *     empty (identical in qdma_reg_7580.h:379,1512-1513)
 *
 * The hardware therefore exposes a per-queue empty bitmap and a global LMGR
 * free counter, but no per-T-CONT byte watermark.  Byte watermarks come from
 * the host-filled shared SRAM waterline table (npu_shared.dba_wl), with each
 * valid entry carrying NPU_DBA_WATERLINE_MAGIC; the hardware bitmap is merged
 * into every report so an active queue without a host watermark is flagged
 * NPU_DBA_REP_UNMEASURED instead of inventing a byte count.
 */
#include "npu_internal.h"
#include "algo_dba.h"

#define NPU_QDMA1_QUEUE_EMPTY_WORD(i) \
    (AIROHA_QDMA1_WAN_BASE + 0x1280u + ((uint32_t)(i) << 2))
#define NPU_QDMA1_DBG_LMGR_STATUS (AIROHA_QDMA1_WAN_BASE + 0x10F0u)
#define NPU_QDMA1_LMGR_FREE_MASK  0x1FFFFu
#define NPU_DBA_DEFAULT_BUDGET    38880u
#define NPU_DBA_SAMPLE_PERIOD     4096u

#define NPU_DBA_CMD_SNAPSHOT   0u
#define NPU_DBA_CMD_GET_REPORT 1u
#define NPU_DBA_CMD_GET_CTRL   2u

struct npu_dba_summary {
    uint32_t seq;
    uint32_t active_tconts;
    uint32_t total_demand;
    uint32_t total_grant;
    uint32_t lmg_free;
    uint32_t samples;
    uint32_t flags;
    uint32_t reserved;
};

static uint32_t g_dba_seq;
static uint32_t g_dba_poll;

static void dba_sample(void)
{
    uint32_t empty_words[8];
    uint32_t i;
    uint32_t lmg_free;
    uint32_t budget;
    uint32_t seq;

    for (i = 0; i < 8u; i++)
        empty_words[i] = npu_mmio_r32(NPU_QDMA1_QUEUE_EMPTY_WORD(i));
    lmg_free = npu_mmio_r32(NPU_QDMA1_DBG_LMGR_STATUS) & NPU_QDMA1_LMGR_FREE_MASK;

    if (npu_sh.dba_ctrl.magic == NPU_DBA_CTRL_MAGIC) {
        if (!npu_sh.dba_ctrl.enabled)
            return;
        budget = npu_sh.dba_ctrl.budget_bytes;
    } else {
        budget = NPU_DBA_DEFAULT_BUDGET;
    }
    seq = ++g_dba_seq;
    if (seq == 0u)
        seq = ++g_dba_seq;
    npu_sh.dba_ctrl.samples = npu_sh.dba_ctrl.samples + 1u;
    npu_dba_compute(npu_sh.dba_wl, empty_words, 1, lmg_free, budget, seq,
                    npu_sh.dba_rep, &npu_sh.dba_ctrl);
}

static int dba_init(uint32_t hart_id)
{
    (void)hart_id;
    g_dba_seq = 0u;
    g_dba_poll = 0u;
    return NPU_RPC_OK;
}

static int dba_on_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;

    (void)hart_id;
    if (!slot || len > sizeof(slot->payload))
        return NPU_RPC_EINVAL;
    switch (slot->cmd_opcode) {
    case NPU_DBA_CMD_SNAPSHOT: {
        struct npu_dba_summary *sum = (struct npu_dba_summary *)slot->payload;

        dba_sample();
        sum->seq = npu_sh.dba_ctrl.seq;
        sum->active_tconts = npu_sh.dba_ctrl.active_tconts;
        sum->total_demand = npu_sh.dba_ctrl.total_demand;
        sum->total_grant = npu_sh.dba_ctrl.total_grant;
        sum->lmg_free = npu_sh.dba_ctrl.lmg_free;
        sum->samples = npu_sh.dba_ctrl.samples;
        sum->flags = npu_sh.dba_ctrl.flags;
        sum->reserved = 0u;
        slot->payload_bytes = sizeof(*sum);
        return NPU_RPC_OK;
    }
    case NPU_DBA_CMD_GET_REPORT: {
        uint32_t idx;
        uint32_t *p = (uint32_t *)slot->payload;

        if (len < 4u)
            return NPU_RPC_EINVAL;
        idx = p[0];
        if (idx >= NPU_DBA_TCONTS)
            return NPU_RPC_EINVAL;
        {
            struct npu_dba_report *out = (struct npu_dba_report *)slot->payload;

            *out = npu_sh.dba_rep[idx];
            slot->payload_bytes = sizeof(*out);
        }
        return NPU_RPC_OK;
    }
    case NPU_DBA_CMD_GET_CTRL: {
        struct npu_dba_ctrl *out = (struct npu_dba_ctrl *)slot->payload;

        *out = npu_sh.dba_ctrl;
        slot->payload_bytes = sizeof(*out);
        return NPU_RPC_OK;
    }
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static void dba_poll(uint32_t hart_id)
{
    g_dba_poll++;
    if ((g_dba_poll % NPU_DBA_SAMPLE_PERIOD) == 0u) {
        npu_hart_mark_busy(hart_id);
        dba_sample();
    }
}

static const struct npu_hart_app dba_app = {
    .name = "dba",
    .preferred_hart = 4,
    .mbox_func_id = AIROHA_MFUNC_DBA,
    .init = dba_init,
    .on_mbox = dba_on_mbox,
    .on_packet = 0,
    .poll_tick = dba_poll,
};
NPU_APP_EXPORT(dba, &dba_app);
