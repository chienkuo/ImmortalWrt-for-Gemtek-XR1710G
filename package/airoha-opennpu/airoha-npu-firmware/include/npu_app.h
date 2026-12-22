/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * OpenNPU micro-application plugin ABI (spec section 3.4).
 */
#ifndef NPU_APP_H
#define NPU_APP_H

#include <stdint.h>

struct npu_pkt_desc {
    uint8_t  *data;
    uint16_t  len;
    uint8_t   src_fport;
    uint8_t   dst_fport;
    uint8_t   channel;
    uint8_t   qid;
    uint16_t  stag_or_gem;
    uint8_t   tunnel_id;
};

struct npu_hart_app {
    const char *name;
    uint8_t     preferred_hart;
    uint8_t     mbox_func_id;
    int  (*init)(uint32_t hart_id);
    int  (*on_mbox)(uint32_t hart_id, void *payload_256b, uint16_t len);
    int  (*on_packet)(uint32_t hart_id, struct npu_pkt_desc *pkt);
    void (*poll_tick)(uint32_t hart_id); /* Non-blocking fast poll step */
};

/*
 * RPC status values carried in mboxArg.ret_status (3 bits).  The value 1
 * means success, matching the handler convention documented in the vendor
 * mailbox reference (tunnel, DBA and HWNAT handlers return 1 on success).
 */
#define NPU_RPC_OK          1
#define NPU_RPC_FAIL        0
#define NPU_RPC_EINVAL      2
#define NPU_RPC_ENOTSUP     3
#define NPU_RPC_EBUSY       4
#define NPU_RPC_ENOMEM      5
#define NPU_RPC_EIO         6
#define NPU_RPC_EPERM       7

/* Exported through the .npu_apps linker section and auto-registered. */
#define NPU_APP_EXPORT(tag, appptr)                                           \
    static const struct npu_hart_app *const __npu_app_##tag                   \
        __attribute__((section(".npu_apps"), used)) = (appptr)

/* Core services available to applications. */
void npu_pkt_emit(uint32_t hart_id, const struct npu_pkt_desc *pkt);
/* Like npu_pkt_emit(), storing a caller cookie; returns 0 on success. */
int npu_pkt_emit_cookie(uint32_t hart_id, const struct npu_pkt_desc *pkt,
                        uint32_t cookie);

/*
 * Dispatch one packet across apps bound to a hart (e.g. AN7552 Hart 1 hosts
 * tunnel, m2u, and sqm).  An app returns NPU_RPC_ENOTSUP when a frame is not
 * meant for it; the first app that claims the frame stops further dispatch so
 * sibling apps cannot double-process or corrupt transformed frames.
 */
static inline int npu_dispatch_packet(const struct npu_hart_app *const *apps,
                                      uint32_t count, uint32_t hart_id,
                                      struct npu_pkt_desc *pkt)
{
    uint32_t i;

    if (!apps || !pkt)
        return NPU_RPC_EINVAL;
    for (i = 0; i < count; i++) {
        const struct npu_hart_app *app = apps[i];
        int rc;

        if (!app || !app->on_packet)
            continue;
        rc = app->on_packet(hart_id, pkt);
        if (rc != NPU_RPC_ENOTSUP)
            return rc;
    }
    return NPU_RPC_ENOTSUP;
}

#endif /* NPU_APP_H */
