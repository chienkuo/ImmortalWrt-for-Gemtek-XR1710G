/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room NPU Wi-Fi Offload (WFO) pluggable backend ABI.
 *
 * This header defines the stable stub/hook contract between the core
 * OpenNPU microkernel (airoha-npu-firmware) and future silicon-specific
 * open-source Wi-Fi offload backends:
 *   - Kite  (MT7916 / MT7996: TDMA RX path, BA reorder)
 *   - Eagle (MT7991 / MT7992 / MT7993: RRO, MSDU page ring, IND CMD ring)
 *
 * Headless PON prototypes build with WIFI=NOWIFI and link only the tiny
 * app_wfo_stub.c (~300 B).  Wi-Fi boards build with WIFI=<CHIP> and
 * WFO_DIR=/path/to/airoha-758x-wfo, optionally adding a backend .c file
 * that exports its vtable via NPU_WFO_BACKEND_EXPORT().
 */
#ifndef AIROHA_WFO_BACKEND_H
#define AIROHA_WFO_BACKEND_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
#endif

#define NPU_WFO_BACKEND_ABI_VERSION 1u

enum wfo_backend_family {
    WFO_BACKEND_NONE    = 0u, /* NOWIFI headless PON prototype */
    WFO_BACKEND_GENERIC = 1u, /* Host-shared SRAM rings + per-STA CoDel/qlimit */
    WFO_BACKEND_KITE    = 2u, /* MT7916 / MT7996 TDMA RX / BA reorder */
    WFO_BACKEND_EAGLE   = 3u, /* MT7991 / MT7992 / MT7993 RRO / MSDU / IND */
};

/* Extended capability bits for future silicon offload backends. */
#define WFO_CAP_KITE_TDMA_RX        (1u << 8)
#define WFO_CAP_KITE_BA_REORDER     (1u << 9)
#define WFO_CAP_EAGLE_RRO           (1u << 16)
#define WFO_CAP_EAGLE_MSDU_PAGE     (1u << 17)
#define WFO_CAP_EAGLE_IND_CMD       (1u << 18)

#ifndef __KERNEL__

struct npu_wfo_backend_stats {
    uint32_t rx_frames;
    uint32_t tx_frames;
    uint32_t rx_drops;
    uint32_t tx_drops;
    uint32_t ring_errors;
    uint32_t reserved[3];
};

struct npu_wfo_backend_ops {
    const char *name;
    uint32_t    abi_version;
    uint32_t    family; /* enum wfo_backend_family */
    uint32_t    caps;   /* WFO_CAP_* bitmask */

    int  (*init)(uint32_t hart_id, uint32_t wifi_profile);
    int  (*ring_cfg)(uint32_t ring_id, uint32_t action,
                     const uint32_t args[4]);
    void (*poll_rx)(uint32_t hart_id);
    void (*poll_tx)(uint32_t hart_id);
    int  (*sta_sync)(uint32_t site_id, uint32_t valid);
    void (*get_stats)(struct npu_wfo_backend_stats *out);
};

/*
 * Static linker-section registration for future silicon WFO backends.
 * Placed in .npu_wfo_backends (declared in npu_an758x.ld).
 */
#define NPU_WFO_BACKEND_EXPORT(tag, ops_ptr)                                  \
    static const struct npu_wfo_backend_ops *const __npu_wfo_be_##tag         \
        __attribute__((section(".npu_wfo_backends"), used)) = (ops_ptr)

#endif /* !__KERNEL__ */

#endif /* AIROHA_WFO_BACKEND_H */
