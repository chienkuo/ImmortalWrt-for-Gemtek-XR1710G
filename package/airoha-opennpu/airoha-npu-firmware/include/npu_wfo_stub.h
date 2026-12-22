/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Minimal NPU-side WFO stub ABI constants for WIFI=NOWIFI builds.
 * Keeps shared DSRAM 0x1e903e80 initialized with deterministic NOWIFI
 * capability metadata so host tools/drivers never time out on MFUNC_WIFI.
 */
#ifndef NPU_WFO_STUB_H
#define NPU_WFO_STUB_H

#include <stdint.h>

#define NPU_WFO_STUB_MAGIC      0x57464F31u /* "WFO1" (matches WFO_CTRL_MAGIC) */
#define NPU_WFO_STUB_VERSION    1u
#define NPU_WFO_STUB_F_NOWIFI   (1u << 0)

#define NPU_WFO_CMD_GET_CAPS    0u
#define NPU_WFO_CMD_GET_STATS   5u

#define NPU_WFO_ERR_OK               0u
#define NPU_WFO_ERR_UNSUPPORTED_RING 2u

struct npu_wfo_stub_ctrl {
    uint32_t magic;
    uint32_t version;
    uint32_t wifi_profile;      /* 0 = NOWIFI */
    uint32_t flags;             /* NPU_WFO_STUB_F_NOWIFI */
    uint32_t tx_head;
    uint32_t tx_tail;
    uint32_t tx_enabled;
    uint32_t tx_max_outstanding;
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t rx_enabled;
    uint32_t rx_reserved;
    uint32_t counters[8];
    uint32_t supported_rings;   /* 0 when NOWIFI */
    uint32_t unsupported_rings; /* 0x80000000 when NOWIFI */
};

struct npu_wfo_stub_cmd {
    uint32_t cmd;
    uint32_t ring_id;
    uint32_t action;
    uint32_t site_id;
    uint32_t arg[4];
};

struct npu_wfo_stub_rsp {
    uint32_t cmd;
    uint32_t status;
    uint32_t detail;
    uint32_t value;
    uint32_t data[8];
};

_Static_assert(sizeof(struct npu_wfo_stub_ctrl) <= 256u, "WFO stub ctrl fits 256B");
_Static_assert(sizeof(struct npu_wfo_stub_rsp) == 48u, "WFO stub rsp is 48B");

#endif /* NPU_WFO_STUB_H */
