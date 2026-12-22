/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * MFUNC_NOTIFY system micro-app: ping, system snapshot and CPU-MHz setting
 * used by the SQM timestamp conversion.  Runs on hart 0 (supervisor).
 */
#include "npu_internal.h"

/* Host contract: kmod-airoha-npu sends cmd_opcode 0x0001 = SET_ROLE. */
#define NPU_NOTIFY_CMD_SET_ROLE    0x0001u
#define NPU_NOTIFY_CMD_PING        0x0010u
#define NPU_NOTIFY_CMD_GET_INFO    0x0011u
#define NPU_NOTIFY_CMD_SET_CPU_MHZ 0x0012u

#define NPU_NOTIFY_INFO_MAGIC      0x4F4E5049u /* "ONPI" */

struct npu_notify_info {
    uint32_t magic;
    uint32_t active_harts;
    uint32_t wifi_profile;
    uint32_t chip_family;
    uint32_t chip_rev;
    uint32_t role_id[NPU_HARTS_MAX];
    uint32_t heartbeat[NPU_HARTS_MAX];
    uint32_t mbox_rx[NPU_HARTS_MAX];
    uint32_t mbox_notify[NPU_HARTS_MAX];
    uint32_t apps_count[NPU_HARTS_MAX];
};

static int notify_init(uint32_t hart_id)
{
    (void)hart_id;
    return NPU_RPC_OK;
}

int npu_notify_handle(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;
    uint32_t cmd;
    uint32_t i;

    if (!slot || len > sizeof(slot->payload))
        return NPU_RPC_EINVAL;
    cmd = slot->cmd_opcode;
    switch (cmd) {
    case NPU_NOTIFY_CMD_SET_ROLE: {
        uint32_t *p = (uint32_t *)slot->payload;

        if (len < 4u || p[0] > NPU_ROLE_MAX)
            return NPU_RPC_EINVAL;
        if (hart_id < NPU_HARTS_MAX)
            npu_rebind_hart_role(hart_id, p[0]);
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case NPU_NOTIFY_CMD_PING: {
        uint32_t *p = (uint32_t *)slot->payload;

        p[0] = 0x4F4E5055u ^ hart_id;
        slot->payload_bytes = 4u;
        return NPU_RPC_OK;
    }
    case NPU_NOTIFY_CMD_GET_INFO: {
        struct npu_notify_info *info = (struct npu_notify_info *)slot->payload;

        info->magic = NPU_NOTIFY_INFO_MAGIC;
        info->active_harts = npu_sh.active_harts;
        info->wifi_profile = npu_sh.wifi_profile;
        info->chip_family = npu_sh.chip_family;
        info->chip_rev = npu_sh.chip_rev;
        for (i = 0; i < NPU_HARTS_MAX; i++) {
            info->role_id[i] = npu_sh.role_id[i];
            info->heartbeat[i] = npu_sh.hart_heartbeat[i];
            info->mbox_rx[i] = npu_sh.mbox_rx_cnt[i];
            info->mbox_notify[i] = npu_sh.mbox_notify_cnt[i];
            info->apps_count[i] = npu_sh.apps_count[i];
        }
        slot->payload_bytes = sizeof(*info);
        return NPU_RPC_OK;
    }
    case NPU_NOTIFY_CMD_SET_CPU_MHZ: {
        uint32_t *p = (uint32_t *)slot->payload;

        npu_set_cpu_mhz(p[0]);
        slot->payload_bytes = 4u;
        return NPU_RPC_OK;
    }
    default:
        return NPU_RPC_ENOTSUP;
    }
}

static int notify_on_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    return npu_notify_handle(hart_id, payload, len);
}

static const struct npu_hart_app notify_app = {
    .name = "notify",
    .preferred_hart = 0,
    .mbox_func_id = AIROHA_MFUNC_NOTIFY,
    .init = notify_init,
    .on_mbox = notify_on_mbox,
    .on_packet = 0,
    .poll_tick = 0,
};
NPU_APP_EXPORT(notify, &notify_app);
