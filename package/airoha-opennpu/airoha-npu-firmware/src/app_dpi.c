/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * MFUNC_DPI: RV32 L7 DPI classifier & rolling audit stream aggregator
 * (hart 1 on NOWIFI AN7581/AN7583, hart 3 on Wi-Fi AN7581).
 */
#include "npu_internal.h"
#include "algo_dpi.h"

static struct npu_dpi_ctx g_dpi __attribute__((aligned(64)));

static int dpi_init(uint32_t hart_id)
{
    npu_dpi_init(&g_dpi, hart_id);
    return NPU_RPC_OK;
}

static int dpi_on_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;

    if (!slot || len > sizeof(slot->payload))
        return NPU_RPC_EINVAL;
    switch (slot->cmd_opcode) {
    case AIROHA_NPU_DPI_CMD_GET_STATS: {
        struct airoha_npu_dpi_stats *out =
            (struct airoha_npu_dpi_stats *)slot->payload;

        g_dpi.stats.hart_id = hart_id;
        g_dpi.stats.max_rules = AIROHA_NPU_DPI_MAX_RULES;
        *out = g_dpi.stats;
        slot->payload_bytes = sizeof(*out);
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_DPI_CMD_RESET_STATS:
        npu_dpi_reset_stats(&g_dpi);
        g_dpi.stats.hart_id = hart_id;
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    case AIROHA_NPU_DPI_CMD_CLEAR_RULES:
        npu_dpi_clear_rules(&g_dpi);
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    case AIROHA_NPU_DPI_CMD_ADD_RULE: {
        const struct airoha_npu_dpi_rule_req *req =
            (const struct airoha_npu_dpi_rule_req *)slot->payload;
        int rc;

        if (len < sizeof(*req))
            return NPU_RPC_EINVAL;
        rc = npu_dpi_add_rule(&g_dpi, req);
        if (rc == -2)
            return NPU_RPC_ENOMEM;
        if (rc != 0)
            return NPU_RPC_EINVAL;
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_DPI_CMD_CLASSIFY_PKT: {
        struct airoha_npu_dpi_pkt_req req;
        struct airoha_npu_dpi_pkt_rsp rsp;
        uint32_t hdr_sz = (uint32_t)offsetof(struct airoha_npu_dpi_pkt_req,
                                             payload);
        uint32_t copy_len;

        if (len < hdr_sz) {
            g_dpi.stats.parse_errors++;
            return NPU_RPC_EINVAL;
        }
        memset(&req, 0, sizeof(req));
        copy_len = len > sizeof(req) ? (uint32_t)sizeof(req) : (uint32_t)len;
        memcpy(&req, slot->payload, copy_len);
        if (req.payload_len > AIROHA_NPU_DPI_PKT_SAMPLE_MAX ||
            len < hdr_sz + req.payload_len) {
            g_dpi.stats.parse_errors++;
            return NPU_RPC_EINVAL;
        }
        npu_dpi_classify_pkt(&g_dpi, &req, npu_now_us() / 1000000u, &rsp);
        memcpy(slot->payload, &rsp, sizeof(rsp));
        slot->payload_bytes = sizeof(rsp);
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_DPI_CMD_AUDIT_INGEST: {
        struct airoha_npu_dpi_audit_batch batch;
        uint32_t hdr_sz = (uint32_t)offsetof(struct airoha_npu_dpi_audit_batch,
                                             events);
        uint32_t copy_len;
        uint32_t i;

        if (len < hdr_sz)
            return NPU_RPC_EINVAL;
        memset(&batch, 0, sizeof(batch));
        copy_len = len > sizeof(batch) ? (uint32_t)sizeof(batch) : (uint32_t)len;
        memcpy(&batch, slot->payload, copy_len);
        if (batch.count == 0u ||
            batch.count > AIROHA_NPU_DPI_AUDIT_BATCH_MAX ||
            len < hdr_sz + batch.count *
                  (uint32_t)sizeof(struct airoha_npu_dpi_audit_event))
            return NPU_RPC_EINVAL;
        for (i = 0u; i < batch.count; i++)
            npu_dpi_audit_ingest(&g_dpi, &batch.events[i]);
        g_dpi.stats.audit_batches_in++;
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_DPI_CMD_AUDIT_DRAIN: {
        struct airoha_npu_dpi_audit_drain_rsp rsp;
        uint32_t start_idx = 0u;

        if (len >= sizeof(start_idx))
            memcpy(&start_idx, slot->payload, sizeof(start_idx));
        npu_dpi_audit_drain(&g_dpi, start_idx, &rsp);
        memcpy(slot->payload, &rsp, sizeof(rsp));
        slot->payload_bytes = sizeof(rsp);
        return NPU_RPC_OK;
    }
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static const struct npu_hart_app dpi_app = {
    .name = "dpi",
    .preferred_hart = 1,
    .mbox_func_id = AIROHA_MFUNC_DPI,
    .init = dpi_init,
    .on_mbox = dpi_on_mbox,
    .on_packet = 0,
    .poll_tick = 0,
};
NPU_APP_EXPORT(dpi, &dpi_app);
