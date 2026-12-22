/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * OpenNPU Wi-Fi Offload (WFO) stub plugin for WIFI=NOWIFI builds.
 *
 * Keeps the MFUNC_WIFI mailbox slot and shared DSRAM WFO_CTRL window
 * (0x1e903e80) cleanly initialized on headless PON prototypes, returning
 * deterministic capability responses instead of mailbox timeouts.
 *
 * Replaced automatically by $(WFO_DIR)/firmware/airoha_wfo_app.c when
 * building with WIFI != NOWIFI (e.g. WFO_DIR=../../airoha-758x-wfo).
 */
#include "npu_internal.h"
#include "npu_shared.h"
#include "npu_wfo_stub.h"

#define WFO_STUB_CTRL ((volatile struct npu_wfo_stub_ctrl *)(uintptr_t) \
    (NPU_SHMEM_BASE + NPU_SHMEM_OFF_WFO_CTRL))

static int wfo_stub_init(uint32_t hart_id)
{
    volatile struct npu_wfo_stub_ctrl *c = WFO_STUB_CTRL;
    uint32_t i;

    if (hart_id != 0u)
        return 0;

    c->magic = 0u;
    npu_fence_rw_w();
    c->version = NPU_WFO_STUB_VERSION;
    c->wifi_profile = 0u;
    c->flags = NPU_WFO_STUB_F_NOWIFI;
    c->tx_head = 0u;
    c->tx_tail = 0u;
    c->tx_enabled = 0u;
    c->tx_max_outstanding = 0u;
    c->rx_head = 0u;
    c->rx_tail = 0u;
    c->rx_enabled = 0u;
    c->rx_reserved = 0u;
    for (i = 0u; i < 8u; i++)
        c->counters[i] = 0u;
    c->supported_rings = 0u;
    c->unsupported_rings = (1u << 31);
    npu_fence_rw_w();
    c->magic = NPU_WFO_STUB_MAGIC;
    npu_fence_rw_rw();
    return 0;
}

static int wfo_stub_on_mbox(uint32_t hart_id, void *payload_256b, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload_256b;
    struct npu_wfo_stub_cmd cmd;
    struct npu_wfo_stub_rsp *rsp;
    uint32_t opcode;

    (void)hart_id;
    if (!slot || len > sizeof(slot->payload))
        return NPU_RPC_EINVAL;

    memset(&cmd, 0, sizeof(cmd));
    if (len >= sizeof(cmd))
        memcpy(&cmd, slot->payload, sizeof(cmd));
    opcode = slot->cmd_opcode;

    rsp = (struct npu_wfo_stub_rsp *)slot->payload;
    memset(rsp, 0, sizeof(*rsp));
    rsp->cmd = opcode;
    slot->payload_bytes = sizeof(*rsp);

    if (opcode == NPU_WFO_CMD_GET_CAPS || opcode == NPU_WFO_CMD_GET_STATS) {
        rsp->status = NPU_WFO_ERR_OK;
        rsp->detail = NPU_WFO_STUB_F_NOWIFI;
        rsp->value = 0u;
        return NPU_RPC_OK;
    }

    rsp->status = NPU_WFO_ERR_UNSUPPORTED_RING;
    rsp->detail = cmd.ring_id;
    rsp->value = NPU_WFO_STUB_F_NOWIFI;
    return NPU_RPC_ENOTSUP;
}

static const struct npu_hart_app npu_app_wfo_stub = {
    .name           = "wfo-stub",
    .preferred_hart = 0u,
    .mbox_func_id   = AIROHA_MFUNC_WIFI,
    .init           = wfo_stub_init,
    .on_mbox        = wfo_stub_on_mbox,
    .on_packet      = NULL,
    .poll_tick      = NULL,
};

NPU_APP_EXPORT(wfo_stub, &npu_app_wfo_stub);
